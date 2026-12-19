#include "ddi-shaders.h"
#include "shader-ingress.h"
#include "ddi-descriptors.h"
#include <cstring>
#include <algorithm>

namespace asb::ddi {

struct CachedShader {
    bool present = false,streamOutputOnly = false;
    std::uint32_t signatureCount = 0;
    ShaderOutputWire signature[128]{};
    StreamOutputWire streamOutput{};
    std::vector<std::uint8_t> bytecode;
};
struct CachedPipeline {
    bool compute = false;
    GraphicsPipelineDescription graphics{}; // normalized: no remote IDs
    ViewInstancingWire views{};
    std::vector<std::byte> root;
    std::array<CachedShader,8> stages{};
};

struct PipelineTopologyState {
    Device *device=nullptr;
    ObjectId identity=0;
    std::shared_ptr<const CachedPipeline> cache;
    std::uint32_t inputCount=0,descriptorMetadata=0;
    bool vertexAdjacency=false;
    std::mutex lock;
    std::bitset<33> attempted;
    ~PipelineTopologyState(){if(identity)device->error(device->transport.release(identity));}
};

namespace {

struct PipelineLibrary {
    explicit PipelineLibrary(Device *owner):device(owner){}
    Device *device;
    std::mutex lock;
    std::map<UINT,std::shared_ptr<const CachedPipeline>> entries;
};

constexpr std::uint64_t libraryMagic=UINT64_C(0x3142494c50425341); // ASBPLIB1
constexpr std::uint8_t converterDigest[32]={0xa4,0x12,0x96,0xb0,0xda,0x21,0x70,0x46,
    0x78,0x51,0x1a,0x6e,0x7f,0xdf,0x8a,0xe1,0xcb,0x73,0x23,0x91,0xea,0xa0,0x01,0xe7,
    0x43,0x3c,0xfe,0xbe,0xe7,0x9f,0x8a};
struct LibraryHeader {
    std::uint64_t magic;
    std::uint32_t format,count;
    std::uint8_t converter[32];
};
struct CacheEntryHeader { std::uint32_t index,compute,rootBytes,stageMask; };
struct CachedShaderHeader {
    std::uint32_t bytecodeBytes,signatureCount,streamOutputOnly,reserved;
    StreamOutputWire streamOutput;
    ShaderOutputWire signature[128];
};
static_assert(sizeof(LibraryHeader)==48);
static_assert(sizeof(CacheEntryHeader)==16);

std::shared_ptr<const CachedPipeline> lookupCachedPipeline(Device *device,const D3D12DDI_LIBRARY_REFERENCE_0010 &ref)
{
    auto *library=static_cast<PipelineLibrary *>(ref.hLibrary.pDrvPrivate);
    if(!library||library->device!=device)return {};
    std::lock_guard<std::mutex> lock(library->lock);
    auto it=library->entries.find(ref.PipelineIndex);
    return it==library->entries.end()?std::shared_ptr<const CachedPipeline>{}:it->second;
}
void restoreCachedShader(Shader &shader,const CachedShader &cache)
{
    shader.bytecode=cache.bytecode;shader.signatureCount=cache.signatureCount;
    std::memcpy(shader.signature,cache.signature,sizeof(shader.signature));
    shader.streamOutput=cache.streamOutput;shader.streamOutputOnly=cache.streamOutputOnly;
}
CachedShader captureShader(const Shader *shader)
{
    CachedShader result{};
    if(!shader)return result;
    result.present=true;result.streamOutputOnly=shader->streamOutputOnly;
    result.signatureCount=shader->signatureCount;
    std::memcpy(result.signature,shader->signature,sizeof(result.signature));
    result.streamOutput=shader->streamOutput;result.bytecode=shader->bytecode;
    return result;
}
struct ViewShaderIdentities {
    Device &device;
    std::array<ObjectId,8> ids{};
    ~ViewShaderIdentities(){for(auto id:ids)if(id)device.transport.release(id);}
};
std::string viewLinkSemantic(const CachedPipeline &cache)
{
    std::string linkSemantic="ASB_INTERNAL_VIEW_LINK";
    const auto lower=[](unsigned char c){return c>='A'&&c<='Z'?c-'A'+'a':c;};
    while(std::any_of(cache.stages.begin(),cache.stages.end(),[&](const auto &stage){
        return std::search(stage.bytecode.begin(),stage.bytecode.end(),linkSemantic.begin(),linkSemantic.end(),
            [&](auto a,auto b){return lower(a)==lower(static_cast<unsigned char>(b));})!=stage.bytecode.end();
    }))linkSemantic+="X";
    return linkSemantic;
}
HRESULT publishAdjacencyVariant(const PipelineTopologyState &);

HRESULT ownPipeline(Device &device,ObjectId identity,std::shared_ptr<const CachedPipeline> cache,
    std::uint32_t descriptorMetadata,D3D12DDI_HPIPELINESTATE handle)
{
    std::shared_ptr<PipelineTopologyState> patch;
    if(!cache->compute){
        const auto &hull=cache->stages[static_cast<unsigned>(ShaderStage::Hull)];
        const auto &geometry=cache->stages[static_cast<unsigned>(ShaderStage::Geometry)];
        const auto topology=cache->graphics.topology;
        const bool vertexAdjacency=(!geometry.present||geometry.streamOutputOnly)&&!hull.present&&
            cache->stages[static_cast<unsigned>(ShaderStage::Vertex)].present&&
            (topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE||topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        const auto count=hull.present?shaderHullInputCount(hull.bytecode):0u;
        if(count||vertexAdjacency){
            try{patch=std::make_shared<PipelineTopologyState>();}
            catch(const std::bad_alloc &){device.transport.release(identity);return E_OUTOFMEMORY;}
            patch->device=&device;patch->identity=identity;patch->cache=cache;
            patch->inputCount=count;patch->descriptorMetadata=descriptorMetadata;patch->vertexAdjacency=vertexAdjacency;
        }
    }
    ::new(handle.pDrvPrivate) Pipeline{&device,identity,std::move(cache),std::move(patch)};
    return S_OK;
}
void preparePipelineTopology(CommandList &list)
{
    const auto &patch=list.topologyPipeline;
    if(!patch)return;
    if(patch->vertexAdjacency){
        if(list.primitiveTopology<D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ||
            list.primitiveTopology>D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ)return;
        std::lock_guard<std::mutex> lock(patch->lock);
        if(patch->attempted.test(VertexAdjacencyVariantKey))return;
        const auto status=publishAdjacencyVariant(*patch);
        traceDdi("VertexAdjacencyVariant",list.primitiveTopology,patch->identity,status);
        if(SUCCEEDED(status))patch->attempted.set(VertexAdjacencyVariantKey);
        else list.error(status);
        return;
    }
    if(list.primitiveTopology<D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST||
        list.primitiveTopology>D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)return;
    const auto count=static_cast<std::uint32_t>(list.primitiveTopology-D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST+1);
    if(count==patch->inputCount)return;
    std::lock_guard<std::mutex> lock(patch->lock);
    if(patch->attempted.test(count))return;
    patch->attempted.set(count);
    auto &device=*patch->device;
    const auto &hull=patch->cache->stages[static_cast<unsigned>(ShaderStage::Hull)].bytecode;
    std::vector<std::uint8_t> alternate,metadata;
    if(!shaderHullInputCountVariant(hull,count,alternate))return;
    const auto publishHull=[&](const std::vector<std::uint8_t> &code,ObjectId &identity){
        metadata.clear();
        const auto *input=&code;
        if(patch->descriptorMetadata&&shaderMipMetadataVariant(code.data(),static_cast<UINT>(code.size()),
            ShaderStage::Hull,patch->cache->root,patch->descriptorMetadata,device.transport.customBorderSupported(),device.transport.viewMetadataStride(),device.transport.samplerHeapCapacity(),device.transport.computeLodSupported(),metadata))
            input=&metadata;
        return device.transport.createShader(ShaderStage::Hull,input->data(),static_cast<UINT>(input->size()),identity);
    };
    if(patch->cache->views.count){
        const auto semantic=viewLinkSemantic(*patch->cache);
        ViewShaderIdentities shaders{device};
        HRESULT status=S_OK;
        for(std::uint32_t i=0;i<patch->cache->views.count;++i){
            std::vector<std::uint8_t> specialized;
            status=shaderViewInstanceVariant(alternate.data(),static_cast<UINT>(alternate.size()),ShaderStage::Hull,i,
                specialized,nullptr,0,3,semantic);
            if(FAILED(status))break;
            status=publishHull(status==S_FALSE?alternate:specialized,shaders.ids[i]);
            if(FAILED(status))break;
        }
        if(SUCCEEDED(status))status=device.transport.setGraphicsTopologyVariant(patch->identity,0,GraphicsTopologyVariant::HullInputCount,count,
            shaders.ids.data(),patch->cache->views.count);
        traceDdi("HullInputCountVariant",count,patch->identity,status);
    }else{
        ObjectId identity=0;
        auto status=publishHull(alternate,identity);
        if(SUCCEEDED(status))status=device.transport.setGraphicsTopologyVariant(patch->identity,identity,GraphicsTopologyVariant::HullInputCount,count);
        traceDdi("HullInputCountVariant",count,identity,status);
        if(identity)device.transport.release(identity);
    }
}
void bindTopologyPipeline(CommandList &list,const std::shared_ptr<PipelineTopologyState> &patch)
{
    list.topologyPipeline=patch;
    if(patch&&std::find(list.topologyPipelines.begin(),list.topologyPipelines.end(),patch)==list.topologyPipelines.end())
        list.topologyPipelines.push_back(patch);
}

void normalize(GraphicsPipelineDescription &d)
{ d.root=d.vertex=d.fragment=d.geometry=d.hull=d.domain=d.mesh=d.amplification=0; }
bool samePipeline(const CachedPipeline &a,const CachedPipeline &b)
{
    if(a.compute!=b.compute||a.root!=b.root||std::memcmp(&a.views,&b.views,sizeof(a.views)))return false;
    if(!a.compute){
        auto x=a.graphics,y=b.graphics;
        if(rasterDepthBias(x)!=rasterDepthBias(y))return false;
        x.raster.depthBias=y.raster.depthBias=0;x.floatDepthBias=y.floatDepthBias=0;
        if(std::memcmp(&x,&y,offsetof(GraphicsPipelineDescription,fragmentOutputMask)+sizeof(x.fragmentOutputMask))||
            x.pipelineFlags!=y.pipelineFlags)return false;
    }
    for(unsigned i=0;i<a.stages.size();++i){
        const auto &x=a.stages[i],&y=b.stages[i];
        if(x.present!=y.present||x.streamOutputOnly!=y.streamOutputOnly||x.bytecode!=y.bytecode||
            x.signatureCount!=y.signatureCount||std::memcmp(x.signature,y.signature,sizeof(x.signature))||
            std::memcmp(&x.streamOutput,&y.streamOutput,sizeof(x.streamOutput)))return false;
    }
    return true;
}
HRESULT publishComputePipelineImpl(GpuPvTransport &transport,const std::vector<std::uint8_t> &code,
    ObjectId rootIdentity,const std::vector<std::byte> &rootWire,std::uint32_t rootMetadata,ObjectId &pipeline)
{
    std::vector<std::uint8_t> mipVariant,lodVariant;
    const auto mip=rootMetadata&&shaderMipMetadataVariant(code.data(),static_cast<UINT>(code.size()),
        ShaderStage::Compute,rootWire,rootMetadata,transport.customBorderSupported(),transport.viewMetadataStride(),transport.samplerHeapCapacity(),transport.computeLodSupported(),mipVariant);
    const auto &source=mip?mipVariant:code;
    const auto lod=!transport.computeLodSupported()&&shaderComputeLodVariant(source.data(),static_cast<UINT>(source.size()),rootWire,lodVariant);
    const auto &variant=lod?lodVariant:source;
    ObjectId helper=0;
    auto status=transport.createShader(ShaderStage::Compute,variant.data(),static_cast<UINT>(variant.size()),helper);
    if(SUCCEEDED(status)){
        status=transport.createComputePipeline(helper,rootIdentity,pipeline);
        transport.release(helper);
    }
    if(mip||lod)traceDdi(mip?"ShaderMipMetadataVariant":"ShaderComputeLODVariant",variant.size(),helper,status);
    return status;
}

HRESULT publishGraphicsPipelineCore(GpuPvTransport &transport,GraphicsPipelineDescription wire,
    const std::vector<std::uint8_t> *hull,const std::vector<std::uint8_t> *domain,
    const std::vector<std::uint8_t> *fragment,ObjectId &pipeline,ObjectId guardVertex=0,
    const std::vector<std::uint8_t> *geometryCode=nullptr,const std::vector<std::uint8_t> *vertexCode=nullptr,
    std::uint32_t rootMetadata=0,const RasterReplayWire *replay=nullptr,bool nativeLegacy=false,
    const std::vector<std::uint8_t> *streamSource=nullptr)
{
    const bool singleSampleOverride=singleSampleOutputlessOverride(wire);
    if(!(wire.pipelineFlags&NativeConservativeRaster)&&wire.blend.alphaToCoverage&&fragment&&shaderWritesCoverage(*fragment))wire.blend.alphaToCoverage=0;
    ObjectId helper=0,compactGeometry=0,fragmentHelper=0;
    std::vector<std::uint8_t> fragmentVariant;
    UINT streamCaptureVertices=0;
    std::vector<std::uint8_t> instanceVertex;
    const bool capturePatch=requiresPatchStreamCapture(wire);
    ShaderOutputWire validity{};
    if(wire.streamOutput.count&&wire.hull&&wire.domain&&!wire.geometry){
        if(!hull||!domain)return E_INVALIDARG;
        std::vector<std::uint8_t> geometry;
        const bool points=(wire.pipelineFlags&NativeTessellationPointOutput)!=0;
        if(!tessellationPassthroughVariant(*hull,*domain,geometry,nullptr,nullptr,nullptr,points))return E_NOTIMPL;
        const auto status=transport.createShader(ShaderStage::Geometry,geometry.data(),
            static_cast<UINT>(geometry.size()),helper);
        if(FAILED(status))return status;
        wire.geometry=helper;
        if(wire.streamOutput.count<31){
            std::vector<std::uint8_t> marked;
            if(tessellationPassthroughVariant(*hull,*domain,marked,&validity,nullptr,nullptr,points))
                transport.createShader(ShaderStage::Geometry,marked.data(),static_cast<UINT>(marked.size()),compactGeometry);
        }
    }else if(wire.streamOutput.count&&wire.streamOutput.count<31&&wire.hull&&wire.domain&&wire.geometry&&geometryCode&&!capturePatch){
        std::vector<std::uint8_t> marked;
        if(shaderStreamOutputMarkerVariant(*geometryCode,marked,validity))
            transport.createShader(ShaderStage::Geometry,marked.data(),static_cast<UINT>(marked.size()),compactGeometry);
    }else if(wire.geometry&&((!wire.hull&&!wire.domain)||capturePatch)&&geometryCode&&wire.streamOutput.count&&
        transport.streamOutputCaptureSupported(wire.streamOutput.rasterizedStream!=UINT32_MAX)){
        std::vector<std::uint8_t> captured;
        const bool rasterized=wire.streamOutput.rasterizedStream!=UINT32_MAX;
        const bool forward=vertexCode&&(rasterized||(!capturePatch&&wire.streamOutput.requiresCapture()&&
            transport.instancedStreamOutputCaptureSupported()))&&shaderStreamOutputInstanceVariant(*vertexCode,instanceVertex,true);
        const auto &source=streamSource?*streamSource:*geometryCode;
        bool ready=forward&&shaderStreamOutputCaptureVariant(ShaderStage::Geometry,source,wire.streamOutput,captured,streamCaptureVertices,true,streamSource!=nullptr);
        if(!ready&&!rasterized){
            instanceVertex.clear();
            ready=shaderStreamOutputCaptureVariant(ShaderStage::Geometry,source,wire.streamOutput,captured,streamCaptureVertices,false,streamSource!=nullptr);
        }
        if(ready&&rasterized&&wire.streamOutput.requiresCapture()&&fragment&&wire.fragment&&
            !dualSourceBlendTarget(wire.blend.targets[0])&&!usesSyntheticRasterGeometry(wire)){
            std::vector<std::uint8_t> projected,pixel;
            if(shaderPruneStageLinkage(ShaderStage::Geometry,*geometryCode,*fragment,projected,pixel,&captured)){
                auto status=transport.createShader(ShaderStage::Geometry,projected.data(),static_cast<UINT>(projected.size()),helper);
                if(FAILED(status))return status;
                wire.geometry=helper;
                if(!pixel.empty()){
                    status=transport.createShader(ShaderStage::Fragment,pixel.data(),static_cast<UINT>(pixel.size()),fragmentHelper);
                    if(FAILED(status)){transport.release(helper);return status;}
                    wire.fragment=fragmentHelper;
                    fragmentVariant=std::move(pixel);
                }
            }
        }
        if(ready){
            const auto captureStatus=transport.createShader(ShaderStage::Geometry,captured.data(),
                static_cast<UINT>(captured.size()),compactGeometry);
            traceDdi("ShaderStreamOutputCaptureVariant",captured.size(),compactGeometry,captureStatus);
        }
        if(!compactGeometry)streamCaptureVertices=0;
    }
    bool fragmentAfterCoverage=(usesSyntheticRasterGeometry(wire)||(wire.pipelineFlags&NativeComposedGeometryRaster))&&
        (wire.pipelineFlags&(NativeForcedRasterCoverage|NativeConservativeRaster));
    if(dualSourceBlendTarget(wire.blend.targets[0])&&(wire.fragmentOutputMask&0xfcu)){
        // Native converter's strict dual-source mode rejects unbound extra
        // declared colors. This variant removes only those unreachable
        // exports with the genuine Microsoft disassembler/assembler.
        if(!fragment||!shaderDualSourceVariant(fragment->data(),static_cast<UINT>(fragment->size()),fragmentVariant)){
            if(compactGeometry)transport.release(compactGeometry);
            if(helper)transport.release(helper);return E_NOTIMPL;
        }
        const auto variantStatus=transport.createShader(ShaderStage::Fragment,fragmentVariant.data(),
            static_cast<UINT>(fragmentVariant.size()),fragmentHelper,fragmentAfterCoverage);
        if(FAILED(variantStatus)){
            if(compactGeometry)transport.release(compactGeometry);
            if(helper)transport.release(helper);return variantStatus;
        }
        wire.fragment=fragmentHelper;wire.fragmentOutputMask&=0x80000003u;
    }
    const auto *lineSource=wire.hull&&wire.domain&&hull&&domain&&shaderTessellationOutputPrimitive(*hull)==2?domain:
        !wire.hull&&!wire.domain&&wire.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE?vertexCode:nullptr;
    const bool quadrilateral=wire.raster.multisample!=0;
    const bool projectedAlphaLine=(wire.pipelineFlags&NativeForcedRasterCoverage)&&wire.raster.antialiasedLine&&!quadrilateral&&!wire.geometry;
    const bool nativeOutputlessAlpha=singleSampleOverride&&lineSource&&wire.raster.antialiasedLine&&!quadrilateral&&!wire.geometry;
    const bool broadcastAlphaLine=(wire.pipelineFlags&NativeSampleBroadcast)&&lineSource&&wire.raster.antialiasedLine&&!quadrilateral&&!wire.geometry;
    const bool alphaColor=wire.colorCount&&wire.colorFormats[0];
    const bool alphaLine=wire.raster.antialiasedLine&&!quadrilateral&&fragment&&wire.fragment&&
        (projectedAlphaLine||nativeOutputlessAlpha||broadcastAlphaLine||(!wire.raster.forcedSamples&&wire.sampleCount==1&&alphaColor))&&
        !wire.depthFormat&&!wire.depth.depthEnable&&!wire.depth.frontEnable&&!wire.depth.backEnable&&!wire.depth.depthBounds&&
        (!wire.blend.alphaToCoverage||nativeOutputlessAlpha||broadcastAlphaLine)&&!shaderWritesCoverage(*fragment);
    const bool aliasedLine=nativeLegacy&&lineSource&&!quadrilateral&&!wire.raster.antialiasedLine&&fragment&&wire.fragment&&
        !wire.raster.forcedSamples&&wire.sampleCount==1&&!wire.depthFormat&&!wire.blend.alphaToCoverage&&
        !(wire.pipelineFlags&(NativeForcedRasterCoverage|NativeSampleBroadcast|NativeConservativeRaster))&&
        !shaderWritesCoverage(*fragment)&&!shaderWritesClipDistance(*lineSource);
    if(lineSource&&(quadrilateral||alphaLine||aliasedLine)&&!wire.geometry&&!wire.mesh&&!wire.streamOutput.count&&
        transport.lineExpansionSupported()&&!(wire.pipelineFlags&NativeViewMapping)){
        const auto *source=fragmentVariant.empty()?fragment:&fragmentVariant;
        std::vector<std::uint8_t> geometry,projected;
        const auto width=aliasedLine?1.0625f:alphaLine||wire.raster.multisample==2?1.0f:D3D12_MULTISAMPLE_ANTIALIAS_LINE_WIDTH;
        auto coverage=LineCoverageMode::None;
        if(aliasedLine)coverage=LineCoverageMode::Aliased;
        else if(alphaLine)coverage=nativeOutputlessAlpha?LineCoverageMode::NativeOutputless:
            broadcastAlphaLine?LineCoverageMode::NativeBroadcastColor:!projectedAlphaLine?LineCoverageMode::Native:
            alphaColor?LineCoverageMode::LogicalColor:LineCoverageMode::LogicalOutputless;
        if(shaderLineGeometryVariant(*lineSource,source,wire.raster.depthClip!=0,width,coverage,
            (wire.pipelineFlags&NativeRasterSamplePattern)!=0,rasterSampleCount(wire),geometry,projected)){
            ObjectId lineGeometry=0,lineFragment=0;
            auto status=transport.createShader(ShaderStage::Geometry,geometry.data(),static_cast<UINT>(geometry.size()),lineGeometry);
            if(SUCCEEDED(status)&&!projected.empty())status=transport.createShader(ShaderStage::Fragment,projected.data(),
                static_cast<UINT>(projected.size()),lineFragment,coverage!=LineCoverageMode::None);
            traceDdi("ShaderLineGeometryVariant",geometry.size(),lineGeometry,status);
            if(SUCCEEDED(status)){
                if(lineFragment){
                    if(fragmentHelper)transport.release(fragmentHelper);
                    fragmentHelper=lineFragment;wire.fragment=lineFragment;fragmentVariant=std::move(projected);
                    fragmentAfterCoverage=coverage!=LineCoverageMode::None;
                }
                helper=lineGeometry;wire.geometry=lineGeometry;wire.pipelineFlags|=NativeLineExpansion;
                wire.raster.cullMode=D3D12_CULL_MODE_NONE;wire.raster.fillMode=D3D12_FILL_MODE_SOLID;wire.raster.frontCCW=0;
            }else{
                if(lineGeometry)transport.release(lineGeometry);
                if(lineFragment)transport.release(lineFragment);
            }
        }
    }
    ObjectId compactVertex=0;
    bool ownsCompactVertex=false;
    if(streamCaptureVertices&&!instanceVertex.empty()){
        ownsCompactVertex=SUCCEEDED(transport.createShader(ShaderStage::Vertex,instanceVertex.data(),
            static_cast<UINT>(instanceVertex.size()),compactVertex));
        if(!ownsCompactVertex){
            transport.release(compactGeometry);compactGeometry=0;streamCaptureVertices=0;
        }
    }else if(compactGeometry&&!streamCaptureVertices&&vertexCode&&(rootMetadata&DescriptorMetadataStreamOutputInstances)){
        std::vector<std::uint8_t> projected;
        if(shaderStreamOutputInstanceVariant(*vertexCode,projected)){
            if(projected.empty())compactVertex=wire.vertex;
            else ownsCompactVertex=SUCCEEDED(transport.createShader(ShaderStage::Vertex,projected.data(),static_cast<UINT>(projected.size()),compactVertex));
        }
    }
    ObjectId fixedBiasFragment=0;
    if(wire.depth.depthEnable&&wire.sampleCount==1&&!wire.streamOutput.count&&
        (wire.depthFormat==0||wire.depthFormat==DXGI_FORMAT_D24_UNORM_S8_UINT)&&
        (rasterDepthBias(wire)!=0||wire.raster.slopeBias!=0||(wire.pipelineFlags&DynamicDepthBias))){
        std::vector<std::uint8_t> emptyFragment,projected;
        const auto *source=fragmentVariant.empty()?fragment:&fragmentVariant;
        if(!source&&!wire.fragment&&shaderEmptyFragment(emptyFragment))source=&emptyFragment;
        if(source&&shaderFixedDepthBiasVariant(*source,projected))
            transport.createShader(ShaderStage::Fragment,projected.data(),static_cast<UINT>(projected.size()),fixedBiasFragment);
    }
    ObjectId statisticsGeometry=0,statisticsDomain=0;
    if(wire.hull&&wire.domain&&!wire.geometry&&!wire.streamOutput.count&&hull&&domain&&transport.tessellationStatisticsCaptureSupported()){
        std::vector<std::uint8_t> geometry,linkedDomain;
        const auto *pixel=fragmentVariant.empty()?fragment:&fragmentVariant;
        if(tessellationPassthroughVariant(*hull,*domain,geometry,nullptr,pixel,&linkedDomain)){
            auto status=linkedDomain.empty()?S_OK:transport.createShader(ShaderStage::Domain,linkedDomain.data(),
                static_cast<UINT>(linkedDomain.size()),statisticsDomain);
            if(SUCCEEDED(status))status=transport.createShader(ShaderStage::Geometry,geometry.data(),
                static_cast<UINT>(geometry.size()),statisticsGeometry);
            if(FAILED(status)&&statisticsDomain){transport.release(statisticsDomain);statisticsDomain=0;}
            traceDdi("ShaderTessellationStatisticsVariant",geometry.size(),statisticsGeometry,status);
        }
    }
    const bool unsupportedAlpha=(projectedAlphaLine||nativeOutputlessAlpha||broadcastAlphaLine)&&!(wire.pipelineFlags&NativeLineExpansion);
    auto status=unsupportedAlpha?E_NOTIMPL:transport.createGraphicsPipeline(wire,pipeline,guardVertex,compactGeometry,
        compactGeometry&&!streamCaptureVertices?&validity:nullptr,compactVertex,fixedBiasFragment,replay,streamCaptureVertices,statisticsGeometry,statisticsDomain);
    ObjectId domainHelper=0;
    if(status==E_NOTIMPL&&!unsupportedAlpha&&wire.domain&&domain){
        std::vector<std::uint8_t> specialized;
        if(shaderDomainInputRowsVariant(*domain,specialized)){
            const auto projectedStatus=transport.createShader(ShaderStage::Domain,specialized.data(),static_cast<UINT>(specialized.size()),domainHelper);
            if(SUCCEEDED(projectedStatus)){
                wire.domain=domainHelper;
                status=transport.createGraphicsPipeline(wire,pipeline,guardVertex,compactGeometry,compactGeometry&&!streamCaptureVertices?&validity:nullptr,compactVertex,fixedBiasFragment,replay,streamCaptureVertices,statisticsGeometry,statisticsDomain);
            }
            traceDdi("ShaderDomainInputRowsVariant",specialized.size(),domainHelper,projectedStatus);
        }
    }
    if(status==E_NOTIMPL&&!unsupportedAlpha&&fragment&&wire.fragment&&!(wire.pipelineFlags&NativeLogicalVisibility)){
        const auto &code=fragmentVariant.empty()?*fragment:fragmentVariant;
        std::vector<std::uint8_t> specialized;
        const auto samples=rasterSampleCount(wire);
        if(shaderRasterSampleCountVariant(code.data(),static_cast<UINT>(code.size()),samples,specialized)){
            ObjectId rasterShader=0;
            status=transport.createShader(ShaderStage::Fragment,specialized.data(),
                static_cast<UINT>(specialized.size()),rasterShader,fragmentAfterCoverage);
            if(SUCCEEDED(status)){
                if(fragmentHelper)transport.release(fragmentHelper);
                fragmentHelper=rasterShader;wire.fragment=fragmentHelper;
                status=transport.createGraphicsPipeline(wire,pipeline,guardVertex,compactGeometry,compactGeometry&&!streamCaptureVertices?&validity:nullptr,compactVertex,0,replay,streamCaptureVertices,statisticsGeometry,statisticsDomain);
            }
        }
    }
    if(statisticsDomain)transport.release(statisticsDomain);
    if(statisticsGeometry)transport.release(statisticsGeometry);
    if(domainHelper)transport.release(domainHelper);
    if(fixedBiasFragment)transport.release(fixedBiasFragment);
    if(fragmentHelper)transport.release(fragmentHelper);
    if(compactVertex&&ownsCompactVertex)transport.release(compactVertex);
    if(compactGeometry)transport.release(compactGeometry);
    if(helper)transport.release(helper);
    return status;
}

HRESULT publishGraphicsPipelineImpl(GpuPvTransport &transport,GraphicsPipelineDescription wire,const std::vector<std::byte> &rootWire,
    std::uint32_t rootMetadata,std::array<PipelineShaderInput,8> stages,ObjectId &pipeline,bool legacyRegisterOutput,bool adjacency=false)
{
    auto &geometryInput=stages[static_cast<unsigned>(ShaderStage::Geometry)];
    auto &vertexInput=stages[static_cast<unsigned>(ShaderStage::Vertex)];
    std::vector<std::uint8_t> prunedVertex;
    if(wire.elementCount==VertexInputElements&&vertexInput.bytecode){
        if(shaderPruneVertexInputsVariant(*vertexInput.bytecode,prunedVertex))vertexInput.bytecode=&prunedVertex;
        else if(transport.vertexFetchSupported()&&shaderVertexFetchVariant(*vertexInput.bytecode,transport,wire,prunedVertex)){
            wire.pipelineFlags|=NativeVertexFetch;
            vertexInput.bytecode=&prunedVertex;
        }
        if(vertexInput.bytecode==&prunedVertex)wire.vertex=0;
    }
    std::vector<std::uint8_t> linkedVertex;
    const auto *fragmentInput=stages[static_cast<unsigned>(ShaderStage::Fragment)].bytecode;
    if(legacyRegisterOutput&&vertexInput.bytecode&&fragmentInput&&!geometryInput.bytecode&&!wire.hull&&!wire.domain&&
        !wire.streamOutput.count&&!(wire.pipelineFlags&NativeVertexRasterDisabled)){
        const auto status=shaderLegacyVertexOutputs(*vertexInput.bytecode,*fragmentInput,linkedVertex);
        if(FAILED(status))return status;
        if(status==S_OK){vertexInput.bytecode=&linkedVertex;wire.vertex=0;}
    }
    std::vector<std::uint8_t> passthroughGeometry,passthroughFragment;
    if(!stages[static_cast<unsigned>(ShaderStage::Hull)].bytecode&&!stages[static_cast<unsigned>(ShaderStage::Domain)].bytecode&&
        (!geometryInput.bytecode||geometryInput.streamOutputOnly)&&
        ((wire.pipelineFlags&NativeVertexPassthroughGeometry)||(geometryInput.streamOutputOnly&&wire.streamOutput.requiresCapture()))){
        const auto *vertex=stages[static_cast<unsigned>(ShaderStage::Vertex)].bytecode;
        auto &pixel=stages[static_cast<unsigned>(ShaderStage::Fragment)];
        if(!vertex||!shaderPassthroughGeometryVariant(*vertex,pixel.bytecode,wire.topology,
            adjacency&&transport.passthroughUsesAdjacency(wire.topology),passthroughGeometry,passthroughFragment))return E_NOTIMPL;
        geometryInput={&passthroughGeometry,false};
        wire.pipelineFlags|=NativeVertexPassthroughGeometry;
        if(!passthroughFragment.empty()){
            wire.fragment=0;
            pixel={&passthroughFragment,false};
        }
    }
    auto &hullInput=stages[static_cast<unsigned>(ShaderStage::Hull)];
    auto &domainInput=stages[static_cast<unsigned>(ShaderStage::Domain)];
    const bool captureDomain=wire.streamOutput.wide()&&hullInput.bytecode&&domainInput.bytecode;
    std::vector<std::uint8_t> streamDomain,pointHull,pointDomain;
    if(captureDomain){
        if(!transport.domainStreamCaptureSupported()||(geometryInput.bytecode&&!geometryInput.streamOutputOnly)||
            wire.streamOutput.rasterizedStream!=UINT32_MAX)return DXGI_ERROR_UNSUPPORTED;
        UINT vertices=0;
        if(!shaderStreamOutputCaptureVariant(ShaderStage::Domain,*domainInput.bytecode,wire.streamOutput,streamDomain,vertices,false))
            return E_NOTIMPL;
        domainInput.bytecode=&streamDomain;
        wire.domain=0;
    }
    if((captureDomain||(wire.streamOutput.count&&wire.streamOutput.count<StreamOutputWire::nativeEntries&&!wire.streamOutput.requiresCapture()))&&
        (!geometryInput.bytecode||geometryInput.streamOutputOnly)&&hullInput.bytecode&&domainInput.bytecode&&
        transport.tessellationPointOutputSupported()&&shaderTessellationOutputPrimitive(*hullInput.bytecode)==1){
        if(!shaderTessellationPointVariants(*hullInput.bytecode,*domainInput.bytecode,wire.streamOutput,pointHull,pointDomain))return E_NOTIMPL;
        hullInput.bytecode=&pointHull;domainInput.bytecode=&pointDomain;
        wire.hull=wire.domain=0;
        wire.pipelineFlags|=NativeTessellationPointOutput;
    }
    std::vector<std::uint8_t> controlVertex,controlHull,patchHull,patchDomain;
    if((wire.pipelineFlags&NativeTessellationPointOutput)&&hullInput.bytecode&&domainInput.bytecode&&
        shaderPruneStageLinkage(ShaderStage::Hull,*hullInput.bytecode,*domainInput.bytecode,patchHull,patchDomain)){
        hullInput.bytecode=&patchHull;
        if(!patchDomain.empty())domainInput.bytecode=&patchDomain;
        wire.hull=wire.domain=0;
    }
    if(vertexInput.bytecode&&hullInput.bytecode&&shaderPruneStageLinkage(ShaderStage::Vertex,
        *vertexInput.bytecode,*hullInput.bytecode,controlVertex,controlHull)){
        vertexInput.bytecode=&controlVertex;wire.vertex=0;
        if(!controlHull.empty()){hullInput.bytecode=&controlHull;wire.hull=0;}
    }
    std::vector<std::uint8_t> isolineHull,isolineDomain;
    if(hullInput.bytecode&&domainInput.bytecode&&shaderIsolineVariants(*hullInput.bytecode,*domainInput.bytecode,isolineHull,isolineDomain)){
        if(!isolineHull.empty()){hullInput.bytecode=&isolineHull;wire.hull=0;}
        domainInput.bytecode=&isolineDomain;wire.domain=0;
    }
    struct StageVariants {
        GpuPvTransport &transport;
        std::array<ObjectId,8> ids{};
        std::array<std::vector<std::uint8_t>,8> code;
        ~StageVariants(){for(auto id:ids)if(id)transport.release(id);}
    } variants{transport};
    ObjectId *stageIds[]={&wire.vertex,&wire.fragment,nullptr,&wire.geometry,&wire.hull,&wire.domain,&wire.mesh,&wire.amplification};
    for(unsigned i=0;i<stages.size();++i){
        if(!stageIds[i]||!stages[i].bytecode||stages[i].streamOutputOnly)continue;
        const auto &code=*stages[i].bytecode;
        const bool mip=rootMetadata&&shaderMipMetadataVariant(code.data(),static_cast<UINT>(code.size()),
            static_cast<ShaderStage>(i),rootWire,rootMetadata,transport.customBorderSupported(),
            transport.viewMetadataStride(),transport.samplerHeapCapacity(),transport.computeLodSupported(),variants.code[i],nullptr,0,stages[i].nativeSampling);
        if(!mip){
            variants.code[i].clear();
            if(*stageIds[i])continue;
        }
        const auto &selected=mip?variants.code[i]:code;
        if(selected.empty()||selected.size()>UINT_MAX)return E_INVALIDARG;
        const auto status=transport.createShader(static_cast<ShaderStage>(i),selected.data(),
            static_cast<UINT>(selected.size()),variants.ids[i]);
        if(mip)traceDdi("ShaderMipMetadataVariant",selected.size(),variants.ids[i],status);
        if(FAILED(status))return status;
        *stageIds[i]=variants.ids[i];
    }
    if(wire.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH&&wire.geometry&&!wire.hull&&!wire.domain){
        const auto i=static_cast<unsigned>(ShaderStage::Geometry);
        if(!stages[i].bytecode)return E_INVALIDARG;
        const auto &source=variants.code[i].empty()?*stages[i].bytecode:variants.code[i];
        std::vector<std::uint8_t> projected;
        auto &hull=variants.code[static_cast<unsigned>(ShaderStage::Hull)];
        auto &domain=variants.code[static_cast<unsigned>(ShaderStage::Domain)];
        if(!shaderGeometryPatchInputVariant(source,projected,hull,domain))return E_NOTIMPL;
        if(!hull.empty()){
            if(!transport.geometryPatchProjectionSupported())return DXGI_ERROR_UNSUPPORTED;
            if(wire.pipelineFlags&NativeListPrimitiveRestart){
                wire.pipelineFlags&=~NativeListPrimitiveRestart;
                wire.stripCut=0;
            }
            wire.pipelineFlags|=NativeGeometryPatchProjection;
            for(const auto stage:{ShaderStage::Hull,ShaderStage::Domain}){
                const auto index=static_cast<unsigned>(stage);
                const auto &code=variants.code[index];
                const auto status=transport.createShader(stage,code.data(),static_cast<UINT>(code.size()),
                    variants.ids[index]);
                if(FAILED(status))return status;
                *stageIds[index]=variants.ids[index];
            }
        }
        ObjectId id=0;
        const auto status=transport.createShader(ShaderStage::Geometry,projected.data(),static_cast<UINT>(projected.size()),id);
        if(FAILED(status))return status;
        if(variants.ids[i])transport.release(variants.ids[i]);
        variants.ids[i]=id;variants.code[i]=std::move(projected);wire.geometry=id;
    }
    if(wire.geometry&&wire.hull&&wire.domain&&wire.streamOutput.count&&wire.streamOutput.rasterizedStream==UINT32_MAX&&
        !requiresPatchStreamCapture(wire)){
        const auto i=static_cast<unsigned>(ShaderStage::Geometry);
        if(stages[i].bytecode){
            const auto &source=variants.code[i].empty()?*stages[i].bytecode:variants.code[i];
            std::vector<std::uint8_t> projected;
            if(shaderStreamOutputControlFlowVariant(source,projected)){
                ObjectId id=0;
                const auto status=transport.createShader(ShaderStage::Geometry,projected.data(),static_cast<UINT>(projected.size()),id);
                traceDdi("ShaderStreamOutputControlFlowVariant",projected.size(),id,status);
                if(FAILED(status))return status;
                if(variants.ids[i])transport.release(variants.ids[i]);
                variants.ids[i]=id;variants.code[i]=std::move(projected);wire.geometry=id;
            }
        }
    }
    if(wire.pipelineFlags&NativeVertexRasterDisabled){
        const auto i=static_cast<unsigned>(ShaderStage::Vertex);
        if(stages[i].bytecode){
            const auto &source=variants.code[i].empty()?*stages[i].bytecode:variants.code[i];
            std::vector<std::uint8_t> projected;
            if(shaderDiscardVertexOutputsVariant(source,projected)){
                ObjectId id=0;
                const auto status=transport.createShader(ShaderStage::Vertex,projected.data(),static_cast<UINT>(projected.size()),id);
                traceDdi("ShaderDiscardVertexOutputsVariant",projected.size(),id,status);
                if(FAILED(status))return status;
                if(variants.ids[i])transport.release(variants.ids[i]);
                variants.ids[i]=id;variants.code[i]=std::move(projected);wire.vertex=id;
            }
        }
    }
    if(wire.fragment&&stages[static_cast<unsigned>(ShaderStage::Fragment)].bytecode){
        const auto i=static_cast<unsigned>(ShaderStage::Fragment);
        const auto &source=variants.code[i].empty()?*stages[i].bytecode:variants.code[i];
        std::vector<std::uint8_t> projected;
        auto status=shaderIntegerAttachmentVariant(source,wire,projected,legacyRegisterOutput);
        if(FAILED(status))return status;
        if(status==S_OK){
            ObjectId id=0;
            status=transport.createShader(ShaderStage::Fragment,projected.data(),static_cast<UINT>(projected.size()),id);
            if(FAILED(status))return status;
            if(variants.ids[i])transport.release(variants.ids[i]);
            variants.ids[i]=id;variants.code[i]=std::move(projected);wire.fragment=id;
        }
    }
    if(transport.framebufferLogicSupported()&&wire.fragment&&stages[static_cast<unsigned>(ShaderStage::Fragment)].bytecode){
        const auto i=static_cast<unsigned>(ShaderStage::Fragment);
        const auto &source=variants.code[i].empty()?*stages[i].bytecode:variants.code[i];
        std::vector<std::uint8_t> projected;
        auto status=shaderFramebufferLogicVariant(source,wire,projected);
        if(FAILED(status))return status;
        if(status==S_OK){
            ObjectId id=0;
            status=transport.createShader(ShaderStage::Fragment,projected.data(),static_cast<UINT>(projected.size()),id);
            if(FAILED(status))return status;
            if(variants.ids[i])transport.release(variants.ids[i]);
            variants.ids[i]=id;variants.code[i]=std::move(projected);wire.fragment=id;
            if(wire.blend.targets[0].logicOp>=D3D12_LOGIC_OP_NOOP)wire.pipelineFlags|=NativeFramebufferLogic;
            for(auto &target:wire.blend.targets)target.logicEnabled=0;
        }
    }
    if(!wire.fragment&&!wire.raster.conservative&&maskedDepthRaster(wire)&&
        transport.maskedDepthFragmentSupported()){
        const auto i=static_cast<unsigned>(ShaderStage::Fragment);
        if(!shaderEmptyFragment(variants.code[i]))return E_NOTIMPL;
        const auto status=transport.createShader(ShaderStage::Fragment,variants.code[i].data(),
            static_cast<UINT>(variants.code[i].size()),variants.ids[i]);
        if(FAILED(status))return status;
        wire.fragment=variants.ids[i];
        wire.fragmentOutputMask=0x80000000u;
        wire.pipelineFlags|=NativeSyntheticPixel;
    }
    const auto code=[&](ShaderStage stage)->const std::vector<std::uint8_t> *{
        const auto i=static_cast<unsigned>(stage);
        return variants.code[i].empty()?stages[i].bytecode:&variants.code[i];
    };
    if(legacyRegisterOutput&&wire.geometry&&wire.fragment){
        const auto *geometry=code(ShaderStage::Geometry),*fragment=code(ShaderStage::Fragment);
        const auto rasterStream=wire.streamOutput.count?wire.streamOutput.rasterizedStream:0;
        std::vector<std::uint8_t> projectedGeometry,projectedFragment;
        if(geometry&&fragment&&shaderGeometryPrimitiveIdLinkage(*geometry,*fragment,rasterStream,projectedGeometry,projectedFragment)){
            const auto gi=static_cast<unsigned>(ShaderStage::Geometry),pi=static_cast<unsigned>(ShaderStage::Fragment);
            ObjectId geometryId=0,fragmentId=0;
            auto status=transport.createShader(ShaderStage::Geometry,projectedGeometry.data(),
                static_cast<UINT>(projectedGeometry.size()),geometryId);
            if(SUCCEEDED(status))status=transport.createShader(ShaderStage::Fragment,projectedFragment.data(),
                static_cast<UINT>(projectedFragment.size()),fragmentId);
            traceDdi("ShaderGeometryPrimitiveIdLinkage",geometryId,fragmentId,status);
            if(FAILED(status)){
                if(geometryId)transport.release(geometryId);
                if(fragmentId)transport.release(fragmentId);
                return status;
            }
            if(variants.ids[gi])transport.release(variants.ids[gi]);
            if(variants.ids[pi])transport.release(variants.ids[pi]);
            variants.ids[gi]=wire.geometry=geometryId;
            variants.ids[pi]=wire.fragment=fragmentId;
            variants.code[gi]=std::move(projectedGeometry);
            variants.code[pi]=std::move(projectedFragment);
        }
    }
    if(wire.mesh){
        const auto *mesh=code(ShaderStage::Mesh);
        std::vector<std::uint8_t> projectedMesh,projectedFragment;
        if(mesh&&meshCullDistancePipelineVariants(*mesh,code(ShaderStage::Fragment),projectedMesh,projectedFragment)){
            const auto publish=[&](ShaderStage stage,std::vector<std::uint8_t> &projected){
                if(projected.empty())return S_OK;
                const auto i=static_cast<unsigned>(stage);
                ObjectId id=0;
                const auto status=transport.createShader(stage,projected.data(),static_cast<UINT>(projected.size()),id);
                traceDdi("ShaderMeshCullDistanceVariant",projected.size(),id,status);
                if(FAILED(status))return status;
                if(variants.ids[i])transport.release(variants.ids[i]);
                variants.ids[i]=id;variants.code[i]=std::move(projected);*stageIds[i]=id;
                return status;
            };
            auto status=publish(ShaderStage::Mesh,projectedMesh);
            if(SUCCEEDED(status))status=publish(ShaderStage::Fragment,projectedFragment);
            if(FAILED(status))return status;
        }
    }
    const auto *vertex=code(ShaderStage::Vertex),*hull=code(ShaderStage::Hull),
        *domain=code(ShaderStage::Domain),*fragment=code(ShaderStage::Fragment);

    if(wire.raster.conservative){
        if(!transport.conservativeRasterSupported())return E_NOTIMPL;
        if((!wire.fragment&&!wire.depth.depthEnable&&!wire.depth.stencilEnable)||
            (wire.streamOutput.count&&wire.streamOutput.rasterizedStream==UINT32_MAX&&transport.conservativeStreamOutputSupported())){
            wire.pipelineFlags|=NativeConservativeNoRaster;
            return publishGraphicsPipelineCore(transport,wire,hull,domain,fragment,pipeline,0,
                code(ShaderStage::Geometry),vertex,rootMetadata);
        }
        const bool conservativeSO=wire.streamOutput.count!=0;
        if(!vertex||!wire.vertex||(wire.fragment&&!fragment)||
            wire.mesh||(conservativeSO&&(!transport.conservativeStreamOutputSupported()||wire.streamOutput.rasterizedStream!=0))||
            ((wire.pipelineFlags&NativeViewMapping)&&!(wire.pipelineFlags&NativeViewShaderRouting))||
            wire.raster.fillMode!=D3D12_FILL_MODE_SOLID)return E_NOTIMPL;
        const bool tessellated=wire.hull&&wire.domain&&hull&&domain;
        const auto *producer=wire.geometry?code(ShaderStage::Geometry):tessellated?domain:vertex;
        const auto stage=wire.geometry?ShaderStage::Geometry:tessellated?ShaderStage::Domain:ShaderStage::Vertex;
        const auto primitive=wire.geometry&&producer?geometryOutputVertices(producer->data(),producer->size()):
            tessellated?shaderTessellationOutputPrimitive(*hull):wire.topology;
        if(!producer||(primitive!=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE&&!(tessellated&&primitive==4)))return E_NOTIMPL;
        std::vector<std::uint8_t> emptyFragment,geometry,coverage,projectedProducer,visibilityQuery;
        const bool syntheticPixel=!fragment;
        if(syntheticPixel&&!shaderEmptyFragment(emptyFragment))return E_NOTIMPL;
        const auto &applicationPixel=syntheticPixel?emptyFragment:*fragment;
        bool sampleFrequency=false;
        if(wire.blend.alphaToCoverage&&shaderWritesCoverage(applicationPixel))wire.blend.alphaToCoverage=0;
        const bool projectedTIR=projectedConservativeTIR(wire)&&transport.forcedRasterCoverageSupported()&&
            transport.rasterSamplePatternSupported()&&(transport.logicalVisibilitySupported()||!shaderWritesClipDistance(*producer));
        const bool projectedOutputless=projectedConservativeOutputlessRaster(wire)&&transport.forcedRasterCoverageSupported()&&
            transport.rasterSamplePatternSupported();
        const bool drawableProjection=transport.conservativeDrawableSupported();
        const bool conservativeBroadcast=conservativeSampleBroadcastRaster(wire)&&
            transport.sampleBroadcastSupported()&&transport.conservativeBroadcastSupported();
        const bool logicalProjection=projectedTIR||projectedOutputless;
        if(projectedOutputless)wire.blend.alphaToCoverage=0;
        const bool requestVisibility=transport.logicalVisibilitySupported()&&
            (projectedTIR||conservativeBroadcast||(projectedOutputless&&transport.logicalOutputlessVisibilitySupported()));
        const auto project=[&](RasterSidecarPlan *sidecar){
            return shaderForcedRasterCoverageStages(*producer,applicationPixel,stage,primitive,1.0f,
                wire.raster.depthClip!=0,!wire.raster.forcedSamples,logicalProjection||conservativeBroadcast,
                geometry,coverage,projectedProducer,sampleFrequency,rasterSampleCount(wire),true,wire.raster.frontCCW!=0,
                requestVisibility?&visibilityQuery:nullptr,conservativeBroadcast&&wire.blend.alphaToCoverage,
                drawableProjection,conservativeSO?&wire.streamOutput:nullptr,sidecar!=nullptr,sidecar);
        };
        RasterSidecarPlan sidecar;
        RasterReplayWire replay{};
        StreamOutputWire capture{};
        if(!project(nullptr)){
            if(conservativeSO||tessellated||wire.geometry||logicalProjection||conservativeBroadcast||
                !transport.conservativeCaptureSupported()||!transport.conservativeReplaySupported()||
                !transport.conservativeSidecarSupported())return E_NOTIMPL;
            geometry.clear();coverage.clear();projectedProducer.clear();visibilityQuery.clear();sampleFrequency=false;
            if(!project(&sidecar)||sampleFrequency||!visibilityQuery.empty()||sidecar.replayVertex.empty()||
                !shaderConservativeCaptureWire(geometry,capture,true))return E_NOTIMPL;
            replay=sidecar.replay;
            capture.rasterizedStream=UINT32_MAX;
        }
        const bool logicalVisibility=!visibilityQuery.empty();
        ObjectId geometryId=0,fragmentId=0,producerId=0;
        auto status=projectedProducer.empty()?S_OK:transport.createShader(stage,projectedProducer.data(),
            static_cast<UINT>(projectedProducer.size()),producerId,false,false);
        if(SUCCEEDED(status))status=transport.createShader(ShaderStage::Geometry,geometry.data(),
            static_cast<UINT>(geometry.size()),geometryId);
        if(SUCCEEDED(status))status=transport.createShader(ShaderStage::Fragment,coverage.data(),
            static_cast<UINT>(coverage.size()),fragmentId,true,true,logicalVisibility?&visibilityQuery:nullptr);
        if(SUCCEEDED(status)){
            auto projected=wire;
            projected.geometry=geometryId;projected.fragment=fragmentId;
            if(producerId)(tessellated?projected.domain:projected.vertex)=producerId;
            projected.pipelineFlags|=NativeConservativeRaster|(wire.geometry?NativeComposedGeometryRaster:0u)|
                (syntheticPixel?NativeSyntheticPixel:0u)|
                (logicalVisibility?NativeLogicalVisibility:0u)|
                (drawableProjection?NativeConservativeDrawable:0u)|
                (conservativeSO?NativeConservativeStreamOutput:0u)|
                (conservativeBroadcast?NativeSampleBroadcast|NativeRasterSamplePattern:0u)|
                (logicalProjection?NativeForcedRasterCoverage|NativeRasterSamplePattern|
                    (sampleFrequency?NativeRasterSampleFrequency:0u):0u);
            if(!sidecar.replayVertex.empty()){
                status=transport.createShader(ShaderStage::Vertex,sidecar.replayVertex.data(),
                    static_cast<UINT>(sidecar.replayVertex.size()),replay.vertex);
                if(SUCCEEDED(status)){
                    projected.streamOutput=capture;
                    projected.pipelineFlags|=NativeConservativeStreamOutput|NativeConservativeCapture|
                        NativeConservativeReplay|NativeConservativeSidecar;
                    traceDdi("ShaderConservativeReplay",replay.elementCount,capture.strides[0],status);
                }
            }
            if(SUCCEEDED(status))status=publishGraphicsPipelineCore(transport,projected,hull,
                tessellated&&producerId?&projectedProducer:domain,&coverage,pipeline,0,&geometry,vertex,
                rootMetadata,replay.vertex?&replay:nullptr);
            if(replay.vertex)transport.release(replay.vertex);
        }
        traceDdi(conservativeBroadcast?"ShaderConservativeRasterBroadcast":
            logicalProjection?"ShaderConservativeRasterProjection":"ShaderConservativeRasterVariant",geometry.size(),geometryId,status);
        if(producerId)transport.release(producerId);
        if(geometryId)transport.release(geometryId);
        if(fragmentId)transport.release(fragmentId);
        return status;
    }
    if(singleSampleBroadcastRaster(wire)&&transport.sampleBroadcastSupported()){
        wire.pipelineFlags|=NativeSampleBroadcast;
        if(wire.fragment){
            if(!fragment)return E_INVALIDARG;
            const auto primitive=hull&&domain?shaderTessellationOutputPrimitive(*hull):wire.topology;
            const bool polygonFacing=wire.geometry||wire.mesh||primitive>=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            const auto validSamples=wire.sampleCount>=32?UINT32_MAX:(1u<<wire.sampleCount)-1u;
            std::vector<std::uint8_t> broadcast;
            if(!shaderSampleBroadcastVariant(*fragment,polygonFacing,!(wire.sampleMask&validSamples),broadcast))return E_NOTIMPL;
            if(!broadcast.empty()){
                const auto i=static_cast<unsigned>(ShaderStage::Fragment);
                ObjectId shader=0;
                const auto status=transport.createShader(ShaderStage::Fragment,broadcast.data(),static_cast<UINT>(broadcast.size()),shader);
                if(FAILED(status))return status;
                if(variants.ids[i])transport.release(variants.ids[i]);
                variants.ids[i]=shader;variants.code[i]=std::move(broadcast);
                wire.fragment=shader;fragment=&variants.code[i];
            }
        }
    }
    const bool outputless=projectedOutputlessRaster(wire);
    const bool forced=projectedForcedRaster(wire,transport.rasterSamplePatternSupported());
    const bool canProject=(forced||outputless)&&transport.forcedRasterCoverageSupported()&&
        vertex&&fragment&&wire.vertex&&wire.fragment&&!wire.mesh&&!wire.streamOutput.count&&
        !wire.depthFormat&&!wire.depth.depthEnable&&!wire.depth.stencilEnable&&
        !wire.depth.frontEnable&&!wire.depth.backEnable&&!wire.depth.depthBounds&&!wire.raster.conservative&&
        !(wire.pipelineFlags&NativeViewMapping);
    if(canProject&&wire.geometry&&transport.aliasedGeometryRasterSupported()&&
        !wire.raster.multisample&&!wire.raster.antialiasedLine){
        const auto *geometry=code(ShaderStage::Geometry);
        if(!geometry)return E_INVALIDARG;
        const auto primitive=geometryOutputVertices(geometry->data(),geometry->size());
        const bool wireframe=primitive==3&&wire.raster.fillMode==D3D12_FILL_MODE_WIREFRAME&&
            transport.projectedWireframeSupported();
        const bool line=primitive==2;
        if(line||wireframe){
            const bool dynamicPattern=transport.rasterSamplePatternSupported();
            std::vector<std::uint8_t> coverage;
            if(!shaderAliasedLineCoverageVariant(*fragment,dynamicPattern,rasterSampleCount(wire),wireframe,coverage))return E_NOTIMPL;
            ObjectId fragmentId=0;
            auto status=coverage.empty()?S_OK:transport.createShader(ShaderStage::Fragment,coverage.data(),
                static_cast<UINT>(coverage.size()),fragmentId);
            if(SUCCEEDED(status)){
                auto projected=wire;
                if(fragmentId)projected.fragment=fragmentId;
                projected.pipelineFlags|=NativeForcedRasterCoverage|NativeAliasedGeometryRaster|
                    (dynamicPattern?NativeRasterSamplePattern:0u);
                if(!projected.colorCount)projected.blend.alphaToCoverage=0;
                if(line)projected.raster.fillMode=D3D12_FILL_MODE_SOLID;
                status=publishGraphicsPipelineCore(transport,projected,hull,domain,
                    fragmentId?&coverage:fragment,pipeline,0,geometry,vertex,rootMetadata);
            }
            traceDdi("ShaderForcedRasterCoverage",coverage.size(),wire.geometry,status);
            if(fragmentId)transport.release(fragmentId);
            return status;
        }
    }
    if(canProject&&wire.geometry&&transport.composedGeometryRasterSupported()){
        const auto *applicationGeometry=code(ShaderStage::Geometry);
        if(!applicationGeometry)return E_INVALIDARG;
        const auto primitive=geometryOutputVertices(applicationGeometry->data(),applicationGeometry->size());
        const bool point=primitive==1,line=primitive==2,triangle=primitive==3;
        const bool quadrilateral=line&&wire.raster.multisample;
        if(point||quadrilateral||(triangle&&wire.raster.fillMode==D3D12_FILL_MODE_SOLID)){
            std::vector<std::uint8_t> geometry,coverageFragment,unusedProducer;
            bool sampleFrequency=false;
            const bool dynamicPattern=transport.rasterSamplePatternSupported();
            const float width=quadrilateral&&wire.raster.multisample==1?D3D12_MULTISAMPLE_ANTIALIAS_LINE_WIDTH:1.0f;
            if(!shaderForcedRasterCoverageStages(*applicationGeometry,*fragment,ShaderStage::Geometry,primitive,width,
                wire.raster.depthClip!=0,outputless,dynamicPattern,geometry,coverageFragment,unusedProducer,sampleFrequency,rasterSampleCount(wire)))
                return E_NOTIMPL;
            ObjectId geometryId=0,fragmentId=0;
            auto status=transport.createShader(ShaderStage::Geometry,geometry.data(),static_cast<UINT>(geometry.size()),geometryId);
            if(SUCCEEDED(status))status=transport.createShader(ShaderStage::Fragment,coverageFragment.data(),
                static_cast<UINT>(coverageFragment.size()),fragmentId,true);
            if(SUCCEEDED(status)){
                auto projected=wire;
                projected.geometry=geometryId;projected.fragment=fragmentId;
                projected.pipelineFlags|=NativeForcedRasterCoverage|NativeComposedGeometryRaster|
                    (dynamicPattern?NativeRasterSamplePattern:0u)|(sampleFrequency?NativeRasterSampleFrequency:0u);
                if(!projected.colorCount)projected.blend.alphaToCoverage=0;
                if(point||line){projected.raster.cullMode=D3D12_CULL_MODE_NONE;projected.raster.fillMode=D3D12_FILL_MODE_SOLID;}
                status=publishGraphicsPipelineCore(transport,projected,hull,domain,&coverageFragment,pipeline,0,&geometry,vertex,rootMetadata);
            }
            traceDdi("ShaderForcedRasterCoverage",geometry.size(),geometryId,status);
            if(geometryId)transport.release(geometryId);
            if(fragmentId)transport.release(fragmentId);
            return status;
        }
    }
    if(canProject&&!wire.geometry){
        const bool tessellated=wire.hull&&wire.domain&&hull&&domain;
        const auto primitive=tessellated?shaderTessellationOutputPrimitive(*hull):wire.topology;
        const bool point=primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        const bool line=primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        const bool quadrilateral=line&&wire.raster.multisample!=0;
        const bool dynamicPattern=transport.rasterSamplePatternSupported();
        const auto projectionFlags=NativeForcedRasterCoverage|(dynamicPattern?NativeRasterSamplePattern:0u);
        if(line&&!quadrilateral&&wire.raster.antialiasedLine){
            wire.pipelineFlags|=projectionFlags;
            if(!wire.colorCount)wire.blend.alphaToCoverage=0;
            return publishGraphicsPipelineCore(transport,wire,hull,domain,fragment,pipeline,0,nullptr,vertex,rootMetadata);
        }
        const bool aliasedLine=line&&!quadrilateral;
        const bool triangle=primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE||(tessellated&&primitive==4);
        const bool aliasedWireframe=triangle&&wire.raster.fillMode==D3D12_FILL_MODE_WIREFRAME&&
            !wire.raster.multisample&&!wire.raster.antialiasedLine&&transport.projectedWireframeSupported();
        if(point||quadrilateral||aliasedLine||aliasedWireframe||(triangle&&wire.raster.fillMode==D3D12_FILL_MODE_SOLID)){
            std::vector<std::uint8_t> geometry,coverageFragment,coverageProducer;
            const auto stage=tessellated?ShaderStage::Domain:ShaderStage::Vertex;
            bool sampleFrequency=false;
            const float width=quadrilateral&&wire.raster.multisample==1?D3D12_MULTISAMPLE_ANTIALIAS_LINE_WIDTH:1.0f;
            if(aliasedLine||aliasedWireframe){
                if(!shaderAliasedLineCoverageVariant(*fragment,dynamicPattern,rasterSampleCount(wire),aliasedWireframe,coverageFragment))return E_NOTIMPL;
            }else if(!shaderForcedRasterCoverageStages(tessellated?*domain:*vertex,*fragment,stage,primitive,width,
                wire.raster.depthClip!=0,outputless,dynamicPattern,geometry,coverageFragment,coverageProducer,sampleFrequency,rasterSampleCount(wire)))
                return E_NOTIMPL;
            ObjectId geometryId=0,fragmentId=0,producerId=0;
            auto status=coverageProducer.empty()?S_OK:transport.createShader(stage,coverageProducer.data(),
                static_cast<UINT>(coverageProducer.size()),producerId,false,false);
            if(SUCCEEDED(status)&&!geometry.empty())status=transport.createShader(ShaderStage::Geometry,geometry.data(),
                static_cast<UINT>(geometry.size()),geometryId);
            if(SUCCEEDED(status)&&!coverageFragment.empty())status=transport.createShader(ShaderStage::Fragment,coverageFragment.data(),
                static_cast<UINT>(coverageFragment.size()),fragmentId,!aliasedLine&&!aliasedWireframe);
            if(SUCCEEDED(status)){
                auto projected=wire;
                if(geometryId)projected.geometry=geometryId;
                if(fragmentId)projected.fragment=fragmentId;
                if(producerId)(tessellated?projected.domain:projected.vertex)=producerId;
                projected.pipelineFlags|=projectionFlags;
                if(sampleFrequency)projected.pipelineFlags|=NativeRasterSampleFrequency;
                if(!wire.colorCount)projected.blend.alphaToCoverage=0;
                if(point||line){
                    projected.raster.cullMode=D3D12_CULL_MODE_NONE;
                    projected.raster.fillMode=D3D12_FILL_MODE_SOLID;
                }
                status=publishGraphicsPipelineCore(transport,projected,hull,tessellated&&producerId?&coverageProducer:domain,
                    fragmentId?&coverageFragment:fragment,pipeline);
            }
            traceDdi("ShaderForcedRasterCoverage",geometry.size(),geometryId,status);
            if(producerId)transport.release(producerId);
            if(geometryId)transport.release(geometryId);
            if(fragmentId)transport.release(fragmentId);
            return status;
        }
    }
    if(!wire.streamOutput.count&&!wire.mesh&&(wire.fragment||wire.depth.depthEnable||wire.depth.stencilEnable)){
        const auto *producer=wire.geometry?code(ShaderStage::Geometry):wire.domain?domain:vertex;
        const auto stage=wire.geometry?ShaderStage::Geometry:wire.domain?ShaderStage::Domain:ShaderStage::Vertex;
        std::vector<std::uint8_t> projectedProducer,geometry,projectedFragment,projectedVertex,projectedHull,projectedDomain;
        if(producer&&cullDistancePipelineVariants(*producer,stage,vertex,wire.hull?hull:nullptr,wire.domain?domain:nullptr,fragment,wire.topology,
            projectedProducer,geometry,projectedFragment,projectedVertex,projectedHull,projectedDomain)){
            struct TemporaryStages {
                GpuPvTransport &transport;
                ObjectId producer=0,geometry=0,fragment=0,vertex=0,hull=0,domain=0;
                ~TemporaryStages(){for(auto id:{producer,geometry,fragment,vertex,hull,domain})if(id)transport.release(id);}
            } ids{transport};
            auto status=projectedProducer.empty()?S_OK:transport.createShader(stage,projectedProducer.data(),
                static_cast<UINT>(projectedProducer.size()),ids.producer);
            if(SUCCEEDED(status)&&!projectedVertex.empty())
                status=transport.createShader(ShaderStage::Vertex,projectedVertex.data(),
                    static_cast<UINT>(projectedVertex.size()),ids.vertex);
            if(SUCCEEDED(status)&&!projectedHull.empty())
                status=transport.createShader(ShaderStage::Hull,projectedHull.data(),
                    static_cast<UINT>(projectedHull.size()),ids.hull);
            if(SUCCEEDED(status)&&!projectedDomain.empty())
                status=transport.createShader(ShaderStage::Domain,projectedDomain.data(),
                    static_cast<UINT>(projectedDomain.size()),ids.domain);
            if(SUCCEEDED(status))status=transport.createShader(ShaderStage::Geometry,geometry.data(),
                static_cast<UINT>(geometry.size()),ids.geometry);
            if(SUCCEEDED(status)&&!projectedFragment.empty())
                status=transport.createShader(ShaderStage::Fragment,projectedFragment.data(),
                    static_cast<UINT>(projectedFragment.size()),ids.fragment);
            if(SUCCEEDED(status)){
                auto projected=wire;
                if(ids.producer){if(stage==ShaderStage::Domain)projected.domain=ids.producer;else projected.vertex=ids.producer;}
                if(ids.vertex)projected.vertex=ids.vertex;
                if(ids.hull)projected.hull=ids.hull;
                if(ids.domain)projected.domain=ids.domain;
                projected.geometry=ids.geometry;
                if(stage!=ShaderStage::Geometry&&transport.cullDistanceStatisticsSupported())
                    projected.pipelineFlags|=NativeCullDistanceGeometry;
                if(ids.fragment)projected.fragment=ids.fragment;
                status=publishGraphicsPipelineCore(transport,projected,ids.hull?&projectedHull:hull,
                    ids.domain?&projectedDomain:stage==ShaderStage::Domain?&projectedProducer:domain,
                    ids.fragment?&projectedFragment:fragment,pipeline);
            }
            traceDdi("ShaderCullGeometryVariant",geometry.size(),ids.geometry,status);
            if(SUCCEEDED(status)||(status!=E_NOTIMPL&&status!=E_INVALIDARG))return status;
        }
    }
    ObjectId guardVertex=0;
    std::vector<std::uint8_t> guardVariant;
    if(vertex&&fragment&&wire.vertex&&wire.fragment&&!wire.geometry&&!wire.hull&&!wire.domain&&!wire.mesh&&
        !wire.streamOutput.count&&wire.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE&&wire.raster.fillMode==D3D12_FILL_MODE_SOLID&&
        transport.guardBandPipelineSupported()&&shaderUsesWaveOps(*fragment)&&shaderGuardBandVariant(*vertex,guardVariant)){
        const auto status=transport.createShader(ShaderStage::Vertex,guardVariant.data(),static_cast<UINT>(guardVariant.size()),guardVertex);
        traceDdi("ShaderGuardBandVariant",guardVariant.size(),guardVertex,status);
        if(FAILED(status))guardVertex=0;
    }
    auto status=publishGraphicsPipelineCore(transport,wire,hull,domain,fragment,pipeline,guardVertex,code(ShaderStage::Geometry),vertex,rootMetadata,nullptr,legacyRegisterOutput,geometryInput.streamSource);
    if(guardVertex)transport.release(guardVertex);
    if(status==E_NOTIMPL&&vertex&&wire.vertex&&wire.geometry&&!wire.hull&&!wire.domain&&!wire.mesh&&!wire.streamOutput.count){
        const auto *geometry=code(ShaderStage::Geometry);
        std::vector<std::uint8_t> projectedVertex,projectedGeometry;
        if(geometry&&geometryDistanceLinkageVariants(*vertex,*geometry,projectedVertex,projectedGeometry)){
            ObjectId vertexId=0,geometryId=0;
            auto variantStatus=transport.createShader(ShaderStage::Vertex,projectedVertex.data(),static_cast<UINT>(projectedVertex.size()),vertexId);
            if(SUCCEEDED(variantStatus))variantStatus=transport.createShader(ShaderStage::Geometry,projectedGeometry.data(),
                static_cast<UINT>(projectedGeometry.size()),geometryId);
            if(SUCCEEDED(variantStatus)){
                auto projected=wire;projected.vertex=vertexId;projected.geometry=geometryId;
                variantStatus=publishGraphicsPipelineCore(transport,projected,nullptr,nullptr,fragment,pipeline,
                    0,&projectedGeometry,&projectedVertex,rootMetadata);
            }
            traceDdi("ShaderGeometryDistanceLinkageVariant",projectedGeometry.size(),geometryId,variantStatus);
            if(vertexId)transport.release(vertexId);
            if(geometryId)transport.release(geometryId);
            if(SUCCEEDED(variantStatus))status=variantStatus;
        }
    }
    if(status==E_NOTIMPL&&vertex&&fragment&&wire.vertex&&wire.fragment&&!wire.geometry&&!wire.hull&&!wire.domain&&!wire.mesh&&
        !wire.streamOutput.count&&(wire.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE||wire.topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE)){
        std::vector<std::uint8_t> geometry,projectedFragment;
        if(rasterBarycentricPipelineVariants(*vertex,*fragment,wire.topology,geometry,projectedFragment)){
            ObjectId geometryId=0,fragmentId=0;
            auto variantStatus=transport.createShader(ShaderStage::Geometry,geometry.data(),static_cast<UINT>(geometry.size()),geometryId);
            if(SUCCEEDED(variantStatus))variantStatus=transport.createShader(ShaderStage::Fragment,projectedFragment.data(),
                static_cast<UINT>(projectedFragment.size()),fragmentId);
            if(SUCCEEDED(variantStatus)){
                auto projected=wire;projected.geometry=geometryId;projected.fragment=fragmentId;
                projected.pipelineFlags|=NativeRasterInputProjection;
                variantStatus=publishGraphicsPipelineCore(transport,projected,nullptr,nullptr,&projectedFragment,pipeline);
            }
            traceDdi("ShaderRasterInputVariant",geometry.size(),geometryId,variantStatus);
            if(geometryId)transport.release(geometryId);
            if(fragmentId)transport.release(fragmentId);
            if(SUCCEEDED(variantStatus))status=variantStatus;
        }
    }
    return status;
}



HRESULT publishComputePipeline(Device &device,const std::vector<std::uint8_t> &code,
    const RootSignature &root,ObjectId &pipeline)
{
    return publishComputePipelineImpl(device.transport,code,root.identity,root.wire,root.descriptorMetadata,pipeline);
}
HRESULT publishGraphicsPipeline(Device &device,GraphicsPipelineDescription wire,const RootSignature &root,
    const std::array<CachedShader,8> &stages,ObjectId &pipeline)
{
    std::array<PipelineShaderInput,8> inputs{};
    for (unsigned i=0;i<stages.size();++i)
        inputs[i]={stages[i].present?&stages[i].bytecode:nullptr,stages[i].streamOutputOnly};
    projectStreamOutputRasterization(wire,inputs[static_cast<unsigned>(ShaderStage::Fragment)].bytecode!=nullptr,false);
    return publishGraphicsPipelineImpl(device.transport,wire,root.wire,root.descriptorMetadata,inputs,pipeline,false);
}

HRESULT publishViewInstancedPipeline(Device &device,GraphicsPipelineDescription wire,const RootSignature &root,const CachedPipeline &cache,ObjectId &pipeline)
{
    if(!cache.views.count)return E_INVALIDARG;
    ViewInstancedPipelineWire group{};group.views=cache.views;
    struct PipelineOwner {
        Device &device;ViewInstancedPipelineWire &group;
        ~PipelineOwner(){for(auto id:group.pipelines)if(id)device.transport.release(id);}
    } owner{device,group};
    std::uint64_t GraphicsPipelineDescription::* const members[8]={
        &GraphicsPipelineDescription::vertex,&GraphicsPipelineDescription::fragment,nullptr,
        &GraphicsPipelineDescription::geometry,&GraphicsPipelineDescription::hull,&GraphicsPipelineDescription::domain,
        &GraphicsPipelineDescription::mesh,&GraphicsPipelineDescription::amplification};
    const auto present=[&](ShaderStage stage){
        const auto &source=cache.stages[static_cast<unsigned>(stage)];
        return source.present&&!source.streamOutputOnly;
    };
    const bool mesh=present(ShaderStage::Mesh),geometry=present(ShaderStage::Geometry),hull=present(ShaderStage::Hull),
        pixel=present(ShaderStage::Fragment),vertexPresent=present(ShaderStage::Vertex);
    const auto routingStage=mesh?ShaderStage::Mesh:geometry?ShaderStage::Geometry:hull?ShaderStage::Domain:ShaderStage::Vertex;
    const auto linkSemantic=viewLinkSemantic(cache);
    const auto fragmentSemantic=linkSemantic+"_RASTER";
    const auto &vertex=cache.stages[static_cast<unsigned>(ShaderStage::Vertex)];
    const bool dynamicVertex=vertexPresent&&(!vertex.signatureCount||
        std::any_of(vertex.signature,vertex.signature+vertex.signatureCount,[](const auto &entry){
            return entry.systemValue==4||entry.systemValue==5;
        }));
    for(UINT view=0;view<cache.views.count;++view){
        auto child=wire;
        std::array<std::vector<std::uint8_t>,8> variants;
        ViewShaderIdentities shaders{device};
        UINT fragmentIndices=0;
        const auto fragmentIndex=static_cast<unsigned>(ShaderStage::Fragment);
        const auto &fragment=cache.stages[fragmentIndex];
        if(fragment.present&&!fragment.bytecode.empty()){
            const auto result=shaderViewInstanceVariant(fragment.bytecode.data(),static_cast<UINT>(fragment.bytecode.size()),
                ShaderStage::Fragment,view,variants[fragmentIndex],nullptr,0,1,fragmentSemantic,&fragmentIndices);
            if(FAILED(result))return result;
            if(result==S_OK){
                const auto status=device.transport.createShader(ShaderStage::Fragment,variants[fragmentIndex].data(),
                    static_cast<UINT>(variants[fragmentIndex].size()),shaders.ids[fragmentIndex]);
                if(FAILED(status))return status;
                child.fragment=shaders.ids[fragmentIndex];
            }
        }
        const bool shaderRouting=device.transport.usesHdv()||geometry||mesh||hull||wire.streamOutput.count||dynamicVertex||fragmentIndices||
            (wire.raster.conservative&&(pixel||wire.depth.depthEnable||wire.depth.stencilEnable));
        if(shaderRouting&&!(root.descriptorMetadata&DescriptorMetadataViewRouting))return E_NOTIMPL;
        child.pipelineFlags|=NativeViewMapping|(shaderRouting?NativeViewShaderRouting:0u);
        for(UINT i=0;i<cache.stages.size();++i){
            const auto &s=cache.stages[i];
            if(i==fragmentIndex||!members[i]||!s.present||s.bytecode.empty())continue;
            const auto stage=static_cast<ShaderStage>(i);
            const auto *routing=shaderRouting&&stage==routingStage?&cache.views.locations[view]:nullptr;
            const UINT linkage=stage==ShaderStage::Vertex&&(geometry||hull)?2u:
                stage==ShaderStage::Hull?3u:stage==ShaderStage::Domain?1u|(geometry?2u:0u):
                stage==ShaderStage::Geometry?1u:0u;
            if(!view&&!routing&&!linkage)continue;
            const auto result=shaderViewInstanceVariant(s.bytecode.data(),static_cast<UINT>(s.bytecode.size()),stage,view,variants[i],
                routing,wire.streamOutput.count?wire.streamOutput.rasterizedStream:0,linkage,linkSemantic,nullptr,
                fragmentIndices,fragmentSemantic,wire.streamOutput.count?&wire.streamOutput:nullptr);
            if(FAILED(result))return result;
            if(result==S_FALSE)continue;
            const auto status=device.transport.createShader(stage,variants[i].data(),static_cast<UINT>(variants[i].size()),shaders.ids[i]);
            if(FAILED(status))return status;
            child.*members[i]=shaders.ids[i];
        }
        auto stages=cache.stages;
        for(unsigned i=0;i<stages.size();++i)if(!variants[i].empty())stages[i].bytecode=std::move(variants[i]);
        const auto status=publishGraphicsPipeline(device,child,root,stages,group.pipelines[view]);
        if(FAILED(status))return status;
    }
    return device.transport.createViewInstancedPipeline(group,pipeline);
}

HRESULT publishAdjacencyVariant(const PipelineTopologyState &state)
{
    auto cache=*state.cache;
    auto &vertex=cache.stages[static_cast<unsigned>(ShaderStage::Vertex)];
    auto &fragment=cache.stages[static_cast<unsigned>(ShaderStage::Fragment)];
    auto &geometry=cache.stages[static_cast<unsigned>(ShaderStage::Geometry)];
    std::vector<std::uint8_t> projectedFragment;
    if(!shaderPassthroughGeometryVariant(vertex.bytecode,fragment.present?&fragment.bytecode:nullptr,
        cache.graphics.topology,state.device->transport.passthroughUsesAdjacency(cache.graphics.topology),
        geometry.bytecode,projectedFragment))return E_NOTIMPL;
    geometry.present=true;
    geometry.streamOutputOnly=false;
    if(!projectedFragment.empty())fragment.bytecode=std::move(projectedFragment);
    auto &device=*state.device;
    RootSignature root{&device,0,std::move(cache.root)};
    auto status=device.transport.createRootSignature(root.wire.data(),static_cast<UINT>(root.wire.size()),
        root.identity,&root.descriptorMetadata);
    if(FAILED(status))return status;
    auto wire=cache.graphics;
    wire.root=root.identity;
    wire.pipelineFlags=(wire.pipelineFlags&~NativeVertexRasterDisabled)|NativeVertexPassthroughGeometry;
    ObjectId variant=0;
    status=cache.views.count?publishViewInstancedPipeline(device,wire,root,cache,variant):
        publishGraphicsPipeline(device,wire,root,cache.stages,variant);
    if(SUCCEEDED(status))status=device.transport.setGraphicsTopologyVariant(state.identity,variant,GraphicsTopologyVariant::VertexAdjacency);
    if(variant)device.transport.release(variant);
    return status;
}

std::size_t libraryGraphicsBytes(const PipelineLibrary &lib)
{
    for(const auto &entry:lib.entries)
        if(entry.second->graphics.pipelineFlags||entry.second->graphics.floatDepthBias)
            return sizeof(GraphicsPipelineDescription);
    return compactGraphicsPipelineBytes;
}
bool librarySize(const PipelineLibrary &lib,SIZE_T &bytes)
{
    bytes=sizeof(LibraryHeader);
    const auto graphicsBytes=libraryGraphicsBytes(lib);
    const bool views=std::any_of(lib.entries.begin(),lib.entries.end(),[](const auto &e){return e.second->views.count!=0;});
    auto add=[&](SIZE_T size){if(size>SIZE_MAX-bytes)return false;bytes+=size;return true;};
    for(const auto &entry:lib.entries){
        const auto &p=*entry.second;
        if(!add(sizeof(CacheEntryHeader))||!add(views?sizeof(GraphicsPipelineDescription)+sizeof(ViewInstancingWire):graphicsBytes)||!add(p.root.size()))return false;
        for(const auto &s:p.stages)if(s.present&&(!add(sizeof(CachedShaderHeader))||!add(s.bytecode.size())))return false;
    }
    return lib.entries.size()<=UINT32_MAX;
}

HRESULT loadLibrary(PipelineLibrary &lib,const void *data,SIZE_T size)
{
    if(!size)return S_OK;
    if(!data||size<sizeof(LibraryHeader))return E_INVALIDARG;
    auto cursor=static_cast<const std::byte *>(data);SIZE_T remain=size;
    auto take=[&](void *dst,SIZE_T bytes){if(bytes>remain)return false;
        if(bytes)std::memcpy(dst,cursor,bytes);cursor+=bytes;remain-=bytes;return true;};
    LibraryHeader h{};if(!take(&h,sizeof(h))||h.magic!=libraryMagic)return E_INVALIDARG;
    if((h.format!=2&&h.format!=3&&h.format!=4)||std::memcmp(h.converter,converterDigest,sizeof(converterDigest)))return D3D12_ERROR_DRIVER_VERSION_MISMATCH;
    const auto graphicsBytes=h.format==2?compactGraphicsPipelineBytes:sizeof(GraphicsPipelineDescription);
    if(h.count>remain/(sizeof(CacheEntryHeader)+graphicsBytes+(h.format==4?sizeof(ViewInstancingWire):0)))return E_INVALIDARG;
    for(UINT i=0;i<h.count;++i){
        CacheEntryHeader e{};auto p=std::make_shared<CachedPipeline>();
        if(!take(&e,sizeof(e))||e.compute>1||!e.rootBytes||e.rootBytes>ASB_GPU_RPC_DATA_CAP||
            (e.stageMask&~255u)||!take(&p->graphics,graphicsBytes)||!validGraphicsPipelineFlags(p->graphics)||
            !p->graphics.streamOutput.validCounts()||
            (p->graphics.pipelineFlags&(NativeViewMapping|NativeViewShaderRouting))||e.rootBytes>remain)return E_INVALIDARG;
        if(p->graphics.root||p->graphics.vertex||p->graphics.fragment||p->graphics.geometry||
            p->graphics.hull||p->graphics.domain||p->graphics.mesh||p->graphics.amplification)return E_INVALIDARG;
        if(h.format==4&&(!take(&p->views,sizeof(p->views))||!validViewInstancing(p->views)||(e.compute&&p->views.count)))return E_INVALIDARG;
        p->compute=e.compute!=0;p->root.resize(e.rootBytes);
        if(!take(p->root.data(),p->root.size()))return E_INVALIDARG;
        for(unsigned j=0;j<p->stages.size();++j)if(e.stageMask&(1u<<j)){
            CachedShaderHeader sw{};
            if(!take(&sw,sizeof(sw))||sw.signatureCount>128||sw.streamOutputOnly>1||sw.reserved||
                !sw.streamOutput.validCounts()||
                sw.bytecodeBytes>ASB_GPU_RPC_DATA_CAP||sw.bytecodeBytes>remain||(!sw.bytecodeBytes&&!sw.streamOutputOnly)||
                (sw.streamOutputOnly&&(j!=static_cast<unsigned>(ShaderStage::Geometry)||!sw.streamOutput.count)))return E_INVALIDARG;
            auto &s=p->stages[j];s.present=true;s.streamOutputOnly=sw.streamOutputOnly!=0;
            s.signatureCount=sw.signatureCount;s.streamOutput=sw.streamOutput;
            std::memcpy(s.signature,sw.signature,sizeof(s.signature));s.bytecode.resize(sw.bytecodeBytes);
            if(!take(s.bytecode.data(),s.bytecode.size()))return E_INVALIDARG;
        }
        if(p->compute ? e.stageMask!=(1u<<static_cast<unsigned>(ShaderStage::Compute)) :
            ((e.stageMask&(1u<<static_cast<unsigned>(ShaderStage::Compute)))||
                bool(e.stageMask&(1u<<static_cast<unsigned>(ShaderStage::Vertex)))==
                bool(e.stageMask&(1u<<static_cast<unsigned>(ShaderStage::Mesh)))))return E_INVALIDARG;
        if(!lib.entries.emplace(e.index,std::move(p)).second)return E_INVALIDARG;
    }
    return remain?E_INVALIDARG:S_OK;
}

template<class Desc>
HRESULT projectRoot(const Desc &description, std::vector<std::byte> &wire)
{
    static_assert(sizeof(D3D12_STATIC_SAMPLER_DESC) == staticSamplerWireBytes);
    const bool local=(description.Flags&D3D12DDI_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)!=0;
    if (description.NumParameters > (local?64u:128u) || (description.NumParameters && !description.pRootParameters) ||
        (description.NumStaticSamplers && !description.pStaticSamplers))
        return E_INVALIDARG;
    RootSignatureHeader header{description.NumParameters, 0, description.NumStaticSamplers,
                               static_cast<UINT>(description.Flags)};
    std::vector<RootParameterWire> parameters;
    std::vector<RootRangeWire> ranges;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    parameters.reserve(header.parameterCount);
    for (UINT i = 0; i < header.parameterCount; ++i) {
        const auto &source = description.pRootParameters[i];
        RootParameterWire target{};
        target.type = static_cast<UINT>(source.ParameterType);
        target.visibility = static_cast<UINT>(source.ShaderVisibility);
        if (source.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            const auto &table = source.DescriptorTable;
            if (!table.pDescriptorRanges || !table.NumDescriptorRanges ||
                table.NumDescriptorRanges > (ASB_GPU_RPC_DATA_CAP / sizeof(RootRangeWire)) - ranges.size())
                return E_INVALIDARG;
            target.firstRange = static_cast<UINT>(ranges.size());
            target.rangeCount = table.NumDescriptorRanges;
            for (UINT r = 0; r < target.rangeCount; ++r) {
                const auto &range = table.pDescriptorRanges[r];
                ranges.push_back({static_cast<UINT>(range.RangeType), range.NumDescriptors, range.BaseShaderRegister,
                    range.RegisterSpace, static_cast<UINT>(range.Flags), range.OffsetInDescriptorsFromTableStart});
            }
        } else if (source.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            target.shaderRegister = source.Constants.ShaderRegister;
            target.registerSpace = source.Constants.RegisterSpace;
            target.constants = source.Constants.Num32BitValues;
        } else {
            target.shaderRegister = source.Descriptor.ShaderRegister;
            target.registerSpace = source.Descriptor.RegisterSpace;
            target.flags = static_cast<UINT>(source.Descriptor.Flags);
        }
        parameters.push_back(target);
    }
    header.rangeCount = static_cast<UINT>(ranges.size());
    std::uint64_t bytes = sizeof(header) + parameters.size() * sizeof(RootParameterWire) +
        ranges.size() * sizeof(RootRangeWire) + std::uint64_t(header.samplerCount) * sizeof(D3D12_STATIC_SAMPLER_DESC);
    if (bytes > ASB_GPU_RPC_DATA_CAP)
        return E_INVALIDARG;
    std::vector<UINT> samplerFlags;
    if constexpr(std::is_same_v<Desc,D3D12DDI_ROOT_SIGNATURE_0100>){
        for(UINT i=0;i<header.samplerCount;++i){
            const auto flags=static_cast<UINT>(description.pStaticSamplers[i].Flags);
            if(flags&~(SamplerUintBorder|SamplerNonNormalized))return E_INVALIDARG;
            if(flags&&!samplerFlags.size())samplerFlags.resize(header.samplerCount);
            if(!samplerFlags.empty())samplerFlags[i]=flags;
        }
        bytes+=samplerFlags.size()*sizeof(UINT);
        if(bytes>ASB_GPU_RPC_DATA_CAP)return E_INVALIDARG;
    }
    samplers.reserve(header.samplerCount);
    for (UINT i = 0; i < header.samplerCount; ++i) {
        const auto &s = description.pStaticSamplers[i];
        samplers.push_back({static_cast<D3D12_FILTER>(s.Filter),
            static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.AddressU), static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.AddressV),
            static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.AddressW), s.MipLODBias, s.MaxAnisotropy,
            static_cast<D3D12_COMPARISON_FUNC>(s.ComparisonFunc), static_cast<D3D12_STATIC_BORDER_COLOR>(s.BorderColor),
            s.MinLOD, s.MaxLOD, s.ShaderRegister, s.RegisterSpace, static_cast<D3D12_SHADER_VISIBILITY>(s.ShaderVisibility)});
    }
    wire.resize(static_cast<std::size_t>(bytes));
    auto *destination = wire.data();
    std::memcpy(destination, &header, sizeof(header));
    destination += sizeof(header);
    if (!parameters.empty()) {
        std::memcpy(destination, parameters.data(), parameters.size() * sizeof(RootParameterWire));
        destination += parameters.size() * sizeof(RootParameterWire);
    }
    if (!ranges.empty()) {
        std::memcpy(destination, ranges.data(), ranges.size() * sizeof(RootRangeWire));
        destination += ranges.size() * sizeof(RootRangeWire);
    }
    if (!samplers.empty()){
        const auto samplerBytes=samplers.size()*sizeof(D3D12_STATIC_SAMPLER_DESC);
        std::memcpy(destination,samplers.data(),samplerBytes);destination+=samplerBytes;
    }
    if(!samplerFlags.empty())std::memcpy(destination,samplerFlags.data(),samplerFlags.size()*sizeof(UINT));
    return S_OK;
}

void createShaderStage(D3D12DDI_HDEVICE handle, const D3D12DDIARG_CREATE_SHADER_0026 *desc,
                       D3D12DDI_HSHADER shaderHandle, ShaderStage stage)
{
    auto *device = static_cast<Device *>(handle.pDrvPrivate);
    if (!device || !shaderHandle.pDrvPrivate)
        return;
    auto *shader = ::new (shaderHandle.pDrvPrivate) Shader{device,stage};
    if (!desc) {
        device->error(E_INVALIDARG);
        return;
    }
    if(!desc->pShaderCode&&desc->LibraryReference.hLibrary.pDrvPrivate){
        try{
            const auto cache=lookupCachedPipeline(device,desc->LibraryReference);
            const auto index=static_cast<unsigned>(stage);
            if(!cache||index>=cache->stages.size()||!cache->stages[index].present||cache->stages[index].streamOutputOnly){
                device->error(E_INVALIDARG);return;
            }
            restoreCachedShader(*shader,cache->stages[index]);
        }catch(const std::bad_alloc &){device->error(E_OUTOFMEMORY);}
        return;
    }
    if (stage == ShaderStage::Vertex || stage == ShaderStage::Geometry || stage == ShaderStage::Fragment) {
        if (auto *io = desc->IOSignatures.Standard) {
            if (io->NumOutputSignatureEntries > 128 ||
                (io->NumOutputSignatureEntries && !io->pOutputSignature)) {
                device->error(E_INVALIDARG); return;
            }
            shader->signatureCount = io->NumOutputSignatureEntries;
            for (UINT i=0;i<shader->signatureCount;++i) {
                const auto &s=io->pOutputSignature[i];
                shader->signature[i]={static_cast<UINT>(s.SystemValue),s.Register,s.Mask,s.Stream};
            }
        }
    }else if(stage==ShaderStage::Domain){
        if(auto *io=desc->IOSignatures.Tessellation){
            if(io->NumOutputSignatureEntries>128||(io->NumOutputSignatureEntries&&!io->pOutputSignature)){
                device->error(E_INVALIDARG);return;
            }
            shader->signatureCount=io->NumOutputSignatureEntries;
            for(UINT i=0;i<shader->signatureCount;++i){
                const auto &s=io->pOutputSignature[i];
                shader->signature[i]={static_cast<UINT>(s.SystemValue),s.Register,s.Mask,s.Stream};
            }
        }
    }
    try {
        std::vector<std::uint8_t> dxil;
        auto status = shaderDxil(*desc, stage, dxil);
        if(SUCCEEDED(status))shader->bytecode=std::move(dxil);
        device->error(status);
    } catch (const std::bad_alloc &) {
        device->error(E_OUTOFMEMORY);
    }
}
}

#if defined(_WIN32)
struct GraphicsPipelineBuild::Work {
    GpuPvTransport &transport;
    GraphicsPipelineDescription description;
    const std::vector<std::byte> &root;
    std::uint32_t metadata;
    std::array<PipelineShaderInput,8> stages;
    bool adjacency;
    PTP_WORK callback=nullptr;
    HRESULT status=E_PENDING;
    ObjectId identity=0;

    static void CALLBACK compile(PTP_CALLBACK_INSTANCE,void *context,PTP_WORK) noexcept
    {
        auto &job=*static_cast<Work *>(context);
        try {
            job.status=publishGraphicsPipelineImpl(job.transport,job.description,job.root,job.metadata,
                job.stages,job.identity,true,job.adjacency);
        } catch(const std::bad_alloc &) { job.status=E_OUTOFMEMORY; }
        catch(...) { job.status=E_FAIL; }
    }
};

GraphicsPipelineBuild::GraphicsPipelineBuild(GpuPvTransport &transport):transport_(transport) {}

GraphicsPipelineBuild::~GraphicsPipelineBuild()
{
    resolve();
    if(identity_)transport_.release(identity_);
}

HRESULT GraphicsPipelineBuild::start(const GraphicsPipelineDescription &wire,const std::vector<std::byte> &root,
    std::uint32_t metadata,const std::array<PipelineShaderInput,8> &stages,bool adjacency)
{
    if((wire.pipelineFlags&NativeAsyncRenderPipeline)&&
        std::all_of(stages.begin(),stages.end(),[](const auto &s){return (!s.bytecode&&!s.streamSource)||s.owner;})){
        pending_.reset(new(std::nothrow) Work{transport_,wire,root,metadata,stages,adjacency});
        if(pending_){
            pending_->callback=CreateThreadpoolWork(Work::compile,pending_.get(),nullptr);
            if(pending_->callback){
                SubmitThreadpoolWork(pending_->callback);
                return S_OK;
            }
            pending_.reset();
        }
    }
    status_=publishGraphicsPipelineImpl(transport_,wire,root,metadata,stages,identity_,true,adjacency);
    return status_;
}

HRESULT GraphicsPipelineBuild::resolve()
{
    if(pending_){
        WaitForThreadpoolWorkCallbacks(pending_->callback,FALSE);
        CloseThreadpoolWork(pending_->callback);
        status_=pending_->status;
        identity_=pending_->identity;
        pending_.reset();
    }
    return status_;
}
#endif
HRESULT publishComputePipelineShared(GpuPvTransport &transport,const std::vector<std::uint8_t> &code,
    ObjectId rootIdentity,const std::vector<std::byte> &rootWire,std::uint32_t rootMetadata,ObjectId &pipeline)
{
    return publishComputePipelineImpl(transport,code,rootIdentity,rootWire,rootMetadata,pipeline);
}

RootSignature::~RootSignature() { if (identity) device->error(device->transport.release(identity)); }
Pipeline::~Pipeline() { if (identity&&!patch) device->error(device->transport.release(identity)); }

void bindPrimitiveTopology(CommandList &list,D3D_PRIMITIVE_TOPOLOGY topology)
{
    list.primitiveTopology=topology;
}
void prepareTopologyDraw(CommandList &list)
{
    if(list.topologyPipeline)preparePipelineTopology(list);
}
void replayPipelineTopology(CommandList &list,const CommandList &bundle)
{
    if(!list.topologyPipeline&&bundle.topologyPipelines.empty()){
        if(bundle.primitiveTopology!=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)list.primitiveTopology=bundle.primitiveTopology;
        return;
    }
    for(const auto &chunk:bundle.stream.chunks()){
        const auto *cursor=reinterpret_cast<const std::byte *>(chunk.words.get());
        const auto *end=cursor+chunk.used;
        while(cursor<end){
            if(end-cursor<sizeof(std::uint64_t))throw std::length_error("bundle packet");
            std::uint64_t header=0;std::memcpy(&header,cursor,sizeof(header));
            const auto opcode=static_cast<CommandOpcode>(header>>56);const auto extent=header&UINT64_C(0x00ffffffffffffff);
            if(!extent||extent>static_cast<std::uint64_t>(end-cursor))throw std::length_error("bundle extent");
            if(opcode==CommandOpcode::SetPipelineState||opcode==CommandOpcode::ClearState){
                ObjectCommand c{};if(extent!=sizeof(c))throw std::length_error("bundle pipeline");
                std::memcpy(&c,cursor,sizeof(c));
                const auto it=std::find_if(bundle.topologyPipelines.begin(),bundle.topologyPipelines.end(),
                    [&](const auto &p){return p->identity==c.object;});
                if(opcode==CommandOpcode::ClearState)list.primitiveTopology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
                bindTopologyPipeline(list,it==bundle.topologyPipelines.end()?nullptr:*it);
            }else if(opcode==CommandOpcode::PrimitiveTopology){
                SingleCommand c{};if(extent!=sizeof(c))throw std::length_error("bundle topology");
                std::memcpy(&c,cursor,sizeof(c));bindPrimitiveTopology(list,static_cast<D3D_PRIMITIVE_TOPOLOGY>(c.value));
            }else if(opcode==CommandOpcode::DrawInstanced||opcode==CommandOpcode::DrawIndexedInstanced||opcode==CommandOpcode::ExecuteIndirect){
                prepareTopologyDraw(list);
            }
            cursor+=extent;
        }
    }
}

SIZE_T APIENTRY pipelineLibrarySize(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *d)
{return h.pDrvPrivate&&d?sizeof(PipelineLibrary):0;}

HRESULT APIENTRY createPipelineLibrary(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *d,
    D3D12DDI_HPIPELINELIBRARY lh)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if(!device||!d||!lh.pDrvPrivate)return E_INVALIDARG;
    auto *library=::new(lh.pDrvPrivate) PipelineLibrary(device);
    HRESULT hr=E_OUTOFMEMORY;
    try{hr=loadLibrary(*library,d->pInitialData,d->InitialDataSize);}catch(const std::bad_alloc &){}
    if(FAILED(hr))library->~PipelineLibrary();return hr;
}
void APIENTRY destroyPipelineLibrary(D3D12DDI_HDEVICE h,D3D12DDI_HPIPELINELIBRARY lh)
{
    auto *library=static_cast<PipelineLibrary *>(lh.pDrvPrivate);
    if(library&&library->device==h.pDrvPrivate)library->~PipelineLibrary();
}
HRESULT APIENTRY addPipelineToLibrary(D3D12DDI_HDEVICE h,D3D12DDI_HPIPELINELIBRARY lh,
    D3D12DDI_HPIPELINESTATE ph,UINT index)
{
    auto *library=static_cast<PipelineLibrary *>(lh.pDrvPrivate);auto *pipeline=static_cast<Pipeline *>(ph.pDrvPrivate);
    if(!library||!pipeline||library->device!=h.pDrvPrivate||pipeline->device!=h.pDrvPrivate||!pipeline->cache)return E_INVALIDARG;
    try{
        std::lock_guard<std::mutex> lock(library->lock);
        auto inserted=library->entries.emplace(index,pipeline->cache);
        // The runtime owns names; the driver may receive the same index for
        // the same immutable pipeline under multiple runtime names.
        return inserted.second||samePipeline(*inserted.first->second,*pipeline->cache)?S_OK:E_INVALIDARG;
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}
SIZE_T APIENTRY serializedLibrarySize(D3D12DDI_HDEVICE h,D3D12DDI_HPIPELINELIBRARY lh)
{
    auto *library=static_cast<PipelineLibrary *>(lh.pDrvPrivate);
    if(!library||library->device!=h.pDrvPrivate)return 0;
    std::lock_guard<std::mutex> lock(library->lock);SIZE_T bytes=0;
    return librarySize(*library,bytes)?bytes:0;
}
HRESULT APIENTRY serializeLibrary(D3D12DDI_HDEVICE h,D3D12DDI_HPIPELINELIBRARY lh,void *blob)
{
    auto *library=static_cast<PipelineLibrary *>(lh.pDrvPrivate);
    if(!blob||!library||library->device!=h.pDrvPrivate)return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(library->lock);SIZE_T bytes=0;
    if(!librarySize(*library,bytes))return E_OUTOFMEMORY;
    auto *cursor=static_cast<std::byte *>(blob);
    auto append=[&](const void *src,SIZE_T count){if(count)std::memcpy(cursor,src,count);cursor+=count;};
    const bool views=std::any_of(library->entries.begin(),library->entries.end(),[](const auto &e){return e.second->views.count!=0;});
    const auto graphicsBytes=views?sizeof(GraphicsPipelineDescription):libraryGraphicsBytes(*library);
    LibraryHeader header{};header.magic=libraryMagic;header.format=views?4:graphicsBytes==compactGraphicsPipelineBytes?2:3;header.count=static_cast<UINT>(library->entries.size());
    std::memcpy(header.converter,converterDigest,sizeof(converterDigest));append(&header,sizeof(header));
    for(const auto &entry:library->entries){
        const auto &p=*entry.second;CacheEntryHeader e{entry.first,p.compute?1u:0u,static_cast<UINT>(p.root.size()),0};
        for(unsigned j=0;j<p.stages.size();++j)if(p.stages[j].present)e.stageMask|=1u<<j;
        append(&e,sizeof(e));append(&p.graphics,graphicsBytes);if(views)append(&p.views,sizeof(p.views));append(p.root.data(),p.root.size());
        for(const auto &s:p.stages)if(s.present){
            CachedShaderHeader sw{};sw.bytecodeBytes=static_cast<UINT>(s.bytecode.size());sw.signatureCount=s.signatureCount;
            sw.streamOutputOnly=s.streamOutputOnly;sw.streamOutput=s.streamOutput;
            std::memcpy(sw.signature,s.signature,sizeof(sw.signature));append(&sw,sizeof(sw));append(s.bytecode.data(),s.bytecode.size());
        }
    }
    return static_cast<SIZE_T>(cursor-static_cast<std::byte *>(blob))==bytes?S_OK:E_UNEXPECTED;
}

SIZE_T APIENTRY rootSignatureSize(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *d)
{
    return h.pDrvPrivate && d && d->Version == D3D12DDI_ROOT_SIGNATURE_VERSION_1_1 ? sizeof(RootSignature) : 0;
}

template<class Desc>
HRESULT createRootSignatureImpl(D3D12DDI_HDEVICE h,const Desc *desc,UINT nodeMask,D3D12DDI_HROOTSIGNATURE rh)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device || !rh.pDrvPrivate || !desc || (nodeMask > 1 && nodeMask != UINT_MAX))
        return E_INVALIDARG;
    try {
        std::vector<std::byte> wire;
        auto status = projectRoot(*desc, wire);
        if (FAILED(status))
            return status;
        ObjectId root = 0;std::uint32_t descriptorMetadata=0;
        status = device->transport.createRootSignature(wire.data(), static_cast<UINT>(wire.size()), root,&descriptorMetadata);
        if (SUCCEEDED(status))
            ::new (rh.pDrvPrivate) RootSignature{device, root,std::move(wire),descriptorMetadata};
        return status;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
}

HRESULT APIENTRY createRootSignature(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *desc,
    D3D12DDI_HROOTSIGNATURE rh)
{
    if(!desc||desc->Version!=D3D12DDI_ROOT_SIGNATURE_VERSION_1_1)return E_INVALIDARG;
    return createRootSignatureImpl(h,desc->pRootSignature_1_1,desc->NodeMask,rh);
}
SIZE_T APIENTRY rootSignatureSize100(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *d)
{ return h.pDrvPrivate&&d&&d->Version==D3D12DDI_ROOT_SIGNATURE_VERSION_1_2?sizeof(RootSignature):0; }
HRESULT APIENTRY createRootSignature100(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *desc,
    D3D12DDI_HROOTSIGNATURE rh)
{
    if(!desc||desc->Version!=D3D12DDI_ROOT_SIGNATURE_VERSION_1_2)return E_INVALIDARG;
    return createRootSignatureImpl(h,desc->pRootSignature_1_2,desc->NodeMask,rh);
}

void APIENTRY destroyRootSignature(D3D12DDI_HDEVICE h, D3D12DDI_HROOTSIGNATURE rh)
{
    auto *root = static_cast<RootSignature *>(rh.pDrvPrivate);
    if (root && root->device == h.pDrvPrivate)
        root->~RootSignature();
}

SIZE_T APIENTRY shaderSize(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATE_SHADER_0026 *d)
{
    return h.pDrvPrivate && d ? sizeof(Shader) : 0;
}

#define ASB_CREATE_SHADER(name, stage) \
void APIENTRY name(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATE_SHADER_0026 *d, D3D12DDI_HSHADER s) \
{ createShaderStage(h, d, s, ShaderStage::stage); }
ASB_CREATE_SHADER(createVertexShader, Vertex)
ASB_CREATE_SHADER(createFragmentShader, Fragment)
ASB_CREATE_SHADER(createComputeShader, Compute)
ASB_CREATE_SHADER(createGeometryShader, Geometry)
ASB_CREATE_SHADER(createHullShader, Hull)
ASB_CREATE_SHADER(createDomainShader, Domain)
ASB_CREATE_SHADER(createMeshShader, Mesh)
ASB_CREATE_SHADER(createAmplificationShader, Amplification)
#undef ASB_CREATE_SHADER

SIZE_T APIENTRY streamOutputShaderSize(D3D12DDI_HDEVICE h,
    const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *d)
{ return h.pDrvPrivate && d ? sizeof(Shader) : 0; }


void APIENTRY createStreamOutputShader(D3D12DDI_HDEVICE h,
    const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *d,D3D12DDI_HSHADER sh)
{
    auto *device=static_cast<Device *>(h.pDrvPrivate);
    if (!device || !sh.pDrvPrivate) return;
    auto *shader=static_cast<Shader *>(sh.pDrvPrivate);
    if(d&&!d->CreateShader.pShaderCode&&d->CreateShader.LibraryReference.hLibrary.pDrvPrivate){
        ::new(shader) Shader{device,ShaderStage::Geometry};
        try{
            const auto cache=lookupCachedPipeline(device,d->CreateShader.LibraryReference);
            const auto index=static_cast<unsigned>(ShaderStage::Geometry);
            if(!cache||!cache->stages[index].present||!cache->stages[index].streamOutput.count){
                device->error(E_INVALIDARG);return;
            }
            const auto &so=cache->stages[index].streamOutput;
            if(d->NumEntries){
                if(d->NumEntries!=so.count||!d->pOutputStreamDecl||d->NumStrides!=so.strideCount||
                    (d->NumStrides&&!d->BufferStridesInBytes)||d->RasterizedStream!=so.rasterizedStream){
                    device->error(E_INVALIDARG);return;
                }
                for(UINT i=0;i<so.count;++i){const auto &x=d->pOutputStreamDecl[i];const auto y=so.entry(i);
                    if(x.Stream!=y.stream||x.OutputSlot!=y.slot||x.RegisterIndex!=y.reg||x.RegisterMask!=y.mask){
                        device->error(E_INVALIDARG);return;
                    }}
                for(UINT i=0;i<so.strideCount;++i)if(d->BufferStridesInBytes[i]!=so.strides[i]){device->error(E_INVALIDARG);return;}
            }
            restoreCachedShader(*shader,cache->stages[index]);
        }catch(const std::bad_alloc &){device->error(E_OUTOFMEMORY);}
        return;
    }
    StreamOutputWire projected{};
    if (!d || !projectStreamOutput(projected,d->NumEntries,d->pOutputStreamDecl,
        d->NumStrides,d->BufferStridesInBytes,d->RasterizedStream)) {
        ::new (shader) Shader{device,ShaderStage::Geometry}; device->error(E_INVALIDARG); return;
    }
    if (d->CreateShader.pShaderCode) {
        createShaderStage(h,&d->CreateShader,sh,ShaderStage::Geometry);
        if(shader->bytecode.empty())return;
    } else {
        ::new (shader) Shader{device,ShaderStage::Geometry};
        shader->streamOutputOnly=true;
    }
    shader->streamOutput=projected;
}

void APIENTRY destroyShader(D3D12DDI_HDEVICE h, D3D12DDI_HSHADER sh)
{
    auto *shader = static_cast<Shader *>(sh.pDrvPrivate);
    if (shader && shader->device == h.pDrvPrivate)
        shader->~Shader();
}

namespace {
static_assert(VertexInputElements == D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT);
struct LayoutState { Device *device; UINT count; VertexElementWire elements[VertexInputElements]; };
template<class T> struct FixedState { Device *device; T wire; };
using BlendState = FixedState<BlendWire>;
using DepthState = FixedState<DepthStencilWire>;
struct RasterizerState { Device *device; RasterizerWire wire; bool floatDepthBias; };

template<class T, class H> T *owned(Device *device, H handle)
{
    auto *state = static_cast<T *>(handle.pDrvPrivate);
    return state && state->device == device ? state : nullptr;
}
template<class T, class H> void destroyState(D3D12DDI_HDEVICE h, H handle)
{
    if (auto *state = owned<T>(static_cast<Device *>(h.pDrvPrivate), handle))
        state->~T();
}
StencilFaceWire faceWire(const D3D12DDI_DEPTH_STENCILOP_DESC &face)
{
    return {static_cast<UINT>(face.StencilFailOp), static_cast<UINT>(face.StencilDepthFailOp),
        static_cast<UINT>(face.StencilPassOp), static_cast<UINT>(face.StencilFunc)};
}
}

SIZE_T APIENTRY elementLayoutSize(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *d)
{ return h.pDrvPrivate && d ? sizeof(LayoutState) : 0; }
void APIENTRY createElementLayout(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *d,
                                  D3D12DDI_HELEMENTLAYOUT sh)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device) return;
    if(d&&sh.pDrvPrivate&&!d->pVertexElements&&d->LibraryReference.hLibrary.pDrvPrivate){
        const auto cache=lookupCachedPipeline(device,d->LibraryReference);
        if(!cache||cache->compute||cache->graphics.elementCount>VertexInputElements||
            (d->NumElements&&d->NumElements!=cache->graphics.elementCount)){device->error(E_INVALIDARG);return;}
        auto *state=::new(sh.pDrvPrivate) LayoutState{device,cache->graphics.elementCount,{}};
        std::memcpy(state->elements,cache->graphics.elements,state->count*sizeof(VertexElementWire));return;
    }
    if (!d || !sh.pDrvPrivate || d->NumElements > VertexInputElements || (d->NumElements && !d->pVertexElements)) {
        device->error(E_INVALIDARG); return;
    }
    auto *state = ::new (sh.pDrvPrivate) LayoutState{device, d->NumElements, {}};
    for (UINT i = 0; i < state->count; ++i) {
        const auto &v = d->pVertexElements[i];
        state->elements[i] = {v.InputSlot, v.AlignedByteOffset, static_cast<UINT>(v.Format),
            static_cast<UINT>(v.InputSlotClass), v.InstanceDataStepRate, v.InputRegister};
    }
}
void APIENTRY destroyElementLayout(D3D12DDI_HDEVICE h, D3D12DDI_HELEMENTLAYOUT sh)
{ destroyState<LayoutState>(h, sh); }
SIZE_T APIENTRY blendStateSize(D3D12DDI_HDEVICE h, const D3D12DDI_BLEND_DESC_0010 *d)
{ return h.pDrvPrivate && d ? sizeof(BlendState) : 0; }
void APIENTRY createBlendState(D3D12DDI_HDEVICE h, const D3D12DDI_BLEND_DESC_0010 *d, D3D12DDI_HBLENDSTATE sh)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device) return;
    if (!d || !sh.pDrvPrivate) { device->error(E_INVALIDARG); return; }
    BlendWire value{};
    value.alphaToCoverage = d->AlphaToCoverageEnable != FALSE;
    value.independent = d->IndependentBlendEnable != FALSE;
    for (UINT i = 0; i < 8; ++i) {
        const auto &v = d->RenderTarget[i];
        value.targets[i] = {v.BlendEnable != FALSE, v.LogicOpEnable != FALSE, static_cast<UINT>(v.SrcBlend),
            static_cast<UINT>(v.DestBlend), static_cast<UINT>(v.BlendOp), static_cast<UINT>(v.SrcBlendAlpha),
            static_cast<UINT>(v.DestBlendAlpha), static_cast<UINT>(v.BlendOpAlpha),
            static_cast<UINT>(v.LogicOp), v.RenderTargetWriteMask};
    }
    ::new (sh.pDrvPrivate) BlendState{device, value};
}
void APIENTRY destroyBlendState(D3D12DDI_HDEVICE h, D3D12DDI_HBLENDSTATE sh)
{ destroyState<BlendState>(h, sh); }
SIZE_T APIENTRY depthStateSize(D3D12DDI_HDEVICE h, const D3D12DDI_DEPTH_STENCIL_DESC_0025 *d)
{ return h.pDrvPrivate && d ? sizeof(DepthState) : 0; }
template<class Desc>
void createDepthStateImpl(D3D12DDI_HDEVICE h,const Desc *d,D3D12DDI_HDEPTHSTENCILSTATE sh,
    UINT readMask,UINT writeMask)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device) return;
    if (!d || !sh.pDrvPrivate) { device->error(E_INVALIDARG); return; }
    DepthStencilWire value{d->DepthEnable != FALSE, static_cast<UINT>(d->DepthWriteMask),
        static_cast<UINT>(d->DepthFunc), d->StencilEnable != FALSE, d->FrontEnable != FALSE,
        d->BackEnable != FALSE, readMask, writeMask, d->DepthBoundsTestEnable != FALSE,
        faceWire(d->FrontFace), faceWire(d->BackFace)};
    ::new (sh.pDrvPrivate) DepthState{device, value};
}
void APIENTRY createDepthState(D3D12DDI_HDEVICE h, const D3D12DDI_DEPTH_STENCIL_DESC_0025 *d, D3D12DDI_HDEPTHSTENCILSTATE sh)
{
    createDepthStateImpl(h,d,sh,d?d->StencilReadMask:0,d?d->StencilWriteMask:0);
}
SIZE_T APIENTRY depthStateSize95(D3D12DDI_HDEVICE h,const D3D12DDI_DEPTH_STENCIL_DESC_0095 *d)
{
    return h.pDrvPrivate&&d?sizeof(DepthState):0;
}
void APIENTRY createDepthState95(D3D12DDI_HDEVICE h,const D3D12DDI_DEPTH_STENCIL_DESC_0095 *d,D3D12DDI_HDEPTHSTENCILSTATE sh)
{
    createDepthStateImpl(h,d,sh,
        d?pairedStencilMask(d->FrontFaceStencilReadMask,d->BackFaceStencilReadMask):0,
        d?pairedStencilMask(d->FrontFaceStencilWriteMask,d->BackFaceStencilWriteMask):0);
}
void APIENTRY destroyDepthState(D3D12DDI_HDEVICE h, D3D12DDI_HDEPTHSTENCILSTATE sh)
{ destroyState<DepthState>(h, sh); }
SIZE_T APIENTRY rasterizerStateSize(D3D12DDI_HDEVICE h, const D3D12DDI_RASTERIZER_DESC_0010 *d)
{ return h.pDrvPrivate && d ? sizeof(RasterizerState) : 0; }
template<class Desc>
void createRasterizerStateImpl(D3D12DDI_HDEVICE h,const Desc *d,D3D12DDI_HRASTERIZERSTATE sh)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device) return;
    if (!d || !sh.pDrvPrivate) { device->error(E_INVALIDARG); return; }
    constexpr bool rasterModes=std::is_same_v<Desc,D3D12DDI_RASTERIZER_DESC_0102>;
    constexpr bool floatBias=std::is_same_v<Desc,D3D12DDI_RASTERIZER_DESC_0099>||rasterModes;
    UINT multisample=0,antialiasedLine=0;
    if constexpr(rasterModes){
        switch(d->LineRasterizationMode){
        case D3D12DDI_LINE_RASTERIZATION_MODE_ALIASED:break;
        case D3D12DDI_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED:antialiasedLine=1;break;
        case D3D12DDI_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE:multisample=1;break;
        case D3D12DDI_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW:multisample=2;break;
        default:device->error(E_INVALIDARG);return;
        }
    }else{
        multisample=d->MultisampleEnable!=FALSE;
        antialiasedLine=d->AntialiasedLineEnable!=FALSE;
    }
    std::int32_t bias;
    if constexpr(floatBias)std::memcpy(&bias,&d->DepthBias,sizeof(bias));
    else bias=d->DepthBias;
    RasterizerWire value{static_cast<UINT>(d->FillMode), static_cast<UINT>(d->CullMode),
        d->FrontCounterClockwise != FALSE, bias, d->DepthBiasClamp, d->SlopeScaledDepthBias,
        d->DepthClipEnable != FALSE, d->ScissorEnable != FALSE, multisample,
        antialiasedLine, d->ForcedSampleCount, static_cast<UINT>(d->ConservativeRasterizationMode)};
    ::new (sh.pDrvPrivate) RasterizerState{device, value,floatBias};
}
void APIENTRY createRasterizerState(D3D12DDI_HDEVICE h,const D3D12DDI_RASTERIZER_DESC_0010 *d,D3D12DDI_HRASTERIZERSTATE sh)
{ createRasterizerStateImpl(h,d,sh); }
SIZE_T APIENTRY rasterizerStateSize99(D3D12DDI_HDEVICE h,const D3D12DDI_RASTERIZER_DESC_0099 *d)
{ return h.pDrvPrivate&&d?sizeof(RasterizerState):0; }
void APIENTRY createRasterizerState99(D3D12DDI_HDEVICE h,const D3D12DDI_RASTERIZER_DESC_0099 *d,D3D12DDI_HRASTERIZERSTATE sh)
{ createRasterizerStateImpl(h,d,sh); }
SIZE_T APIENTRY rasterizerStateSize102(D3D12DDI_HDEVICE h,const D3D12DDI_RASTERIZER_DESC_0102 *d)
{ return h.pDrvPrivate&&d?sizeof(RasterizerState):0; }
void APIENTRY createRasterizerState102(D3D12DDI_HDEVICE h,const D3D12DDI_RASTERIZER_DESC_0102 *d,D3D12DDI_HRASTERIZERSTATE sh)
{ createRasterizerStateImpl(h,d,sh); }
void APIENTRY destroyRasterizerState(D3D12DDI_HDEVICE h, D3D12DDI_HRASTERIZERSTATE sh)
{ destroyState<RasterizerState>(h, sh); }

SIZE_T APIENTRY pipelineSize(D3D12DDI_HDEVICE h, const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *d)
{
    return h.pDrvPrivate && d ? sizeof(Pipeline) : 0;
}

template<class Desc>
HRESULT createPipelineImpl(D3D12DDI_HDEVICE h,const Desc *desc,D3D12DDI_HPIPELINESTATE ph,UINT flags)
{
    auto *device = static_cast<Device *>(h.pDrvPrivate);
    if (!device || !desc || !ph.pDrvPrivate || desc->NodeMask > 1 ||
        (flags&~(DynamicDepthBias|DynamicIndexStripCut)))
        return E_INVALIDARG;
    auto *root = owned<RootSignature>(device, desc->hRootSignature);
    if (!root || !root->identity)
        return E_INVALIDARG;
    try {
    auto cache=std::make_shared<CachedPipeline>();cache->root=root->wire;
    const auto expected=lookupCachedPipeline(device,desc->LibraryReference);
    if(desc->LibraryReference.hLibrary.pDrvPrivate&&!expected)return E_INVALIDARG;
    if(expected&&!desc->hComputeShader.pDrvPrivate&&!desc->hVertexShader.pDrvPrivate&&!desc->hMeshShader.pDrvPrivate){
        // A runtime may load from its cached index without re-creating
        // individual stage handles. Recreate the genuine stored compiler
        // inputs rather than manufacturing a placeholder pipeline.
        if(expected->root!=root->wire)return E_INVALIDARG;
        ObjectId remote=0;HRESULT result;
        if(expected->compute)result=publishComputePipeline(*device,
            expected->stages[static_cast<unsigned>(ShaderStage::Compute)].bytecode,*root,remote);
        else{
            auto wire=expected->graphics;normalize(wire);wire.root=root->identity;
            result=expected->views.count?publishViewInstancedPipeline(*device,wire,*root,*expected,remote):
                publishGraphicsPipeline(*device,wire,*root,expected->stages,remote);
        }
        if(SUCCEEDED(result))result=ownPipeline(*device,remote,expected,root->descriptorMetadata,ph);
        return result;
    }
    ObjectId pipeline = 0;
    HRESULT status;
    if (desc->hComputeShader.pDrvPrivate) {
        auto *shader = owned<Shader>(device, desc->hComputeShader);
        if (!shader || shader->stage != ShaderStage::Compute || shader->bytecode.empty())
            return E_INVALIDARG;
        cache->compute=true;
        cache->stages[static_cast<unsigned>(ShaderStage::Compute)]=captureShader(shader);
        if(expected&&!samePipeline(*expected,*cache))return E_INVALIDARG;
        status = publishComputePipeline(*device,shader->bytecode,*root,pipeline);
    } else {
        auto *vertex = owned<Shader>(device, desc->hVertexShader);
        auto *fragment = owned<Shader>(device, desc->hPixelShader);
        auto *geometry = owned<Shader>(device, desc->hGeometryShader);
        auto *hull = owned<Shader>(device, desc->hHullShader);
        auto *domain = owned<Shader>(device, desc->hDomainShader);
        auto *mesh = owned<Shader>(device, desc->hMeshShader);
        auto *amplification = owned<Shader>(device, desc->hAmplificationShader);
        auto *layout = owned<LayoutState>(device, desc->hElementLayout);
        auto *blend = owned<BlendState>(device, desc->hBlendState);
        auto *depth = owned<DepthState>(device, desc->hDepthStencilState);
        auto *rasterizer = owned<RasterizerState>(device, desc->hRasterizerState);
        auto validStage = [](D3D12DDI_HSHADER handle, Shader *shader, ShaderStage stage) {
            return !handle.pDrvPrivate || (shader && (!shader->bytecode.empty() ||
                (stage == ShaderStage::Geometry && shader->streamOutputOnly && shader->streamOutput.count)) && shader->stage == stage);
        };
        if (!validStage(desc->hVertexShader,vertex,ShaderStage::Vertex) ||
            !validStage(desc->hPixelShader,fragment,ShaderStage::Fragment) ||
            !validStage(desc->hGeometryShader,geometry,ShaderStage::Geometry) ||
            !validStage(desc->hHullShader,hull,ShaderStage::Hull) ||
            !validStage(desc->hDomainShader,domain,ShaderStage::Domain) ||
            !validStage(desc->hMeshShader,mesh,ShaderStage::Mesh) ||
            !validStage(desc->hAmplificationShader,amplification,ShaderStage::Amplification) ||
            bool(vertex) == bool(mesh) || bool(hull) != bool(domain) ||
            (mesh && (geometry || hull || domain || layout)) || (!mesh && amplification) ||
            !blend || !depth || !rasterizer || (desc->hElementLayout.pDrvPrivate && !layout) || desc->NumRenderTargets > 8)
            return E_INVALIDARG;
        const auto &view=desc->ViewInstancingDesc;
        if(view.ViewInstanceCount){
            if(!device->transport.viewInstancingSupported())return E_NOTIMPL;
            if(view.ViewInstanceCount>MaxViewInstances||!view.pViewInstanceLocations||(UINT(view.Flags)&~1u))return E_INVALIDARG;
            cache->views.count=view.ViewInstanceCount;cache->views.flags=UINT(view.Flags);
            for(UINT i=0;i<cache->views.count;++i)cache->views.locations[i]={view.pViewInstanceLocations[i].ViewportArrayIndex,
                view.pViewInstanceLocations[i].RenderTargetArrayIndex};
        }
        GraphicsPipelineDescription wire{};
        wire.root = root->identity;
        wire.topology = static_cast<UINT>(desc->PrimitiveTopologyType);
        wire.stripCut = static_cast<UINT>(desc->IBStripCutValue);
        wire.sampleCount = desc->SampleDesc.Count;
        wire.sampleQuality = desc->SampleDesc.Quality;
        wire.sampleMask = desc->SampleMask;
        wire.colorCount = desc->NumRenderTargets;
        for (UINT i = 0; i < wire.colorCount; ++i)
            wire.colorFormats[i] = static_cast<UINT>(desc->RTVFormats[i]);
        wire.depthFormat = static_cast<UINT>(desc->DSVFormat);
        wire.blend = blend->wire;
        if(fragment&&fragment->signatureCount){
            wire.fragmentOutputMask=0x80000000u;
            for(UINT i=0;i<fragment->signatureCount;++i){
                const auto &entry=fragment->signature[i];
                // WDK color registers have no explicit system name in
                // the standard signature or the target name (64).
                if(entry.reg<8&&entry.mask&&(entry.systemValue==0||entry.systemValue==64))
                    wire.fragmentOutputMask|=1u<<entry.reg;
            }
        }
        if(!validDualSourceTargets(wire))return E_INVALIDARG;
        for(UINT i=0;i<wire.colorCount;++i){
            const auto &target=wire.blend.targets[wire.blend.independent?i:0];
            if(target.logicEnabled&&(target.enabled||wire.blend.independent||target.logicOp>15))return E_INVALIDARG;
        }
        wire.depth = depth->wire;
        wire.raster = rasterizer->wire;
        wire.pipelineFlags=flags;
        wire.floatDepthBias=rasterizer->floatDepthBias;
        if (geometry && geometry->streamOutput.count) {
            wire.streamOutput=geometry->streamOutput;
            const auto *source=geometry->streamOutputOnly ? (domain?domain:vertex) : geometry;
            if (!source) return E_INVALIDARG;
            if(!wire.streamOutput.wide()){
                wire.streamOutput.signatureCount=source->signatureCount;
                std::memcpy(wire.streamOutput.signature,source->signature,
                    source->signatureCount*sizeof(ShaderOutputWire));
            }
        }
        if (layout) {
            wire.elementCount = layout->count;
            std::memcpy(wire.elements, layout->elements, layout->count * sizeof(VertexElementWire));
        }
        cache->graphics=wire;normalize(cache->graphics);
        cache->stages[static_cast<unsigned>(ShaderStage::Vertex)]=captureShader(vertex);
        cache->stages[static_cast<unsigned>(ShaderStage::Fragment)]=captureShader(fragment);
        cache->stages[static_cast<unsigned>(ShaderStage::Geometry)]=captureShader(geometry);
        cache->stages[static_cast<unsigned>(ShaderStage::Hull)]=captureShader(hull);
        cache->stages[static_cast<unsigned>(ShaderStage::Domain)]=captureShader(domain);
        cache->stages[static_cast<unsigned>(ShaderStage::Mesh)]=captureShader(mesh);
        cache->stages[static_cast<unsigned>(ShaderStage::Amplification)]=captureShader(amplification);
        if(expected&&!samePipeline(*expected,*cache))return E_INVALIDARG;
        status=cache->views.count?publishViewInstancedPipeline(*device,wire,*root,*cache,pipeline):
            publishGraphicsPipeline(*device,wire,*root,cache->stages,pipeline);
    }
    if (SUCCEEDED(status))
        status=ownPipeline(*device,pipeline,std::move(cache),root->descriptorMetadata,ph);
    return status;
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}

HRESULT createGenericProgramPipeline(Device &device,const D3D12DDI_GENERIC_PROGRAM_DESC_0108 &program,
    const std::array<const ProgramShader *,8> &stages,RootSignature &root,UINT nodeMask,std::shared_ptr<Pipeline> &output)
{
    if(program.NumSubobjects&&!program.pSubobjects)return E_INVALIDARG;
    const bool compute=stages[UINT(ShaderStage::Compute)]!=nullptr;
    if(compute&&(program.NumSubobjects||
        std::count_if(stages.begin(),stages.end(),[](const auto *stage){return stage!=nullptr;})!=1))return E_INVALIDARG;
    D3D12DDI_HDEVICE h{&device};
    D3D12DDIARG_CREATE_PIPELINE_STATE_0075 desc{};
    desc.hRootSignature={&root};desc.SampleMask=UINT_MAX;desc.SampleDesc={1,0};desc.NodeMask=nodeMask;
    D3D12DDI_BLEND_DESC_0010 blend{};
    for(auto &target:blend.RenderTarget){
        target.SrcBlend=target.SrcBlendAlpha=D3D12DDI_BLEND_ONE;
        target.DestBlend=target.DestBlendAlpha=D3D12DDI_BLEND_ZERO;
        target.BlendOp=target.BlendOpAlpha=D3D12DDI_BLEND_OP_ADD;
        target.LogicOp=D3D12DDI_LOGIC_OP_NOOP;target.RenderTargetWriteMask=D3D12DDI_COLOR_WRITE_ENABLE_ALL;
    }
    D3D12DDI_DEPTH_STENCIL_DESC_0095 depth{};
    depth.DepthEnable=TRUE;depth.DepthWriteMask=D3D12DDI_DEPTH_WRITE_MASK_ALL;depth.DepthFunc=D3D12DDI_COMPARISON_FUNC_LESS;
    depth.FrontFaceStencilReadMask=depth.FrontFaceStencilWriteMask=depth.BackFaceStencilReadMask=depth.BackFaceStencilWriteMask=0xff;
    depth.FrontFace=depth.BackFace={D3D12DDI_STENCIL_OP_KEEP,D3D12DDI_STENCIL_OP_KEEP,
        D3D12DDI_STENCIL_OP_KEEP,D3D12DDI_COMPARISON_FUNC_ALWAYS};
    D3D12DDI_RASTERIZER_DESC_0102 raster{};
    raster.FillMode=D3D12DDI_FILL_MODE_SOLID;raster.CullMode=D3D12DDI_CULL_MODE_BACK;
    raster.DepthClipEnable=TRUE;raster.ScissorEnable=TRUE;
    D3D12DDIARG_CREATEELEMENTLAYOUT_0010 layout{};
    const D3D12DDI_STREAM_OUTPUT_DESC_0108 *streamOutput=nullptr;
    UINT flags=0;std::bitset<32> seen;
    for(UINT i=0;i<program.NumSubobjects;++i){
        const auto *sub=program.pSubobjects[i];
        if(!sub||!sub->pDesc||UINT(sub->Type)>=seen.size()||seen.test(UINT(sub->Type)))return E_INVALIDARG;
        seen.set(UINT(sub->Type));
        switch(sub->Type){
        case D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
            if(static_cast<const D3D12DDI_GLOBAL_ROOT_SIGNATURE_0054 *>(sub->pDesc)->hGlobalRootSignature.pDrvPrivate!=&root)return E_INVALIDARG;
            break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
            streamOutput=static_cast<const D3D12DDI_STREAM_OUTPUT_DESC_0108 *>(sub->pDesc);break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_BLEND:{
            const auto &value=*static_cast<const D3D12DDI_BLEND_DESC *>(sub->pDesc);
            blend.AlphaToCoverageEnable=value.AlphaToCoverageEnable;blend.IndependentBlendEnable=value.IndependentBlendEnable;
            std::copy(std::begin(value.RenderTarget),std::end(value.RenderTarget),std::begin(blend.RenderTarget));break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
            desc.SampleMask=static_cast<const D3D12DDI_SAMPLE_MASK_0084 *>(sub->pDesc)->SampleMask;break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_RASTERIZER:
            raster=*static_cast<const D3D12DDI_RASTERIZER_DESC_0102 *>(sub->pDesc);break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            depth=*static_cast<const D3D12DDI_DEPTH_STENCIL_DESC_0095 *>(sub->pDesc);break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:{
            const auto &value=*static_cast<const D3D12DDIARG_CREATEELEMENTLAYOUT *>(sub->pDesc);
            if(value.NumElements>VertexInputElements||(value.NumElements&&!value.pVertexElements))return E_INVALIDARG;
            layout.pVertexElements=value.pVertexElements;layout.NumElements=value.NumElements;break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            desc.IBStripCutValue=*static_cast<const D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE *>(sub->pDesc);break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            desc.PrimitiveTopologyType=static_cast<const D3D12DDI_PRIMITIVE_TOPOLOGY_DESC_0084 *>(sub->pDesc)->PrimitiveTopology;break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:{
            const auto &value=*static_cast<const D3D12DDI_RT_FORMAT_ARRAY *>(sub->pDesc);
            if(value.NumRenderTargets>8)return E_INVALIDARG;
            desc.NumRenderTargets=value.NumRenderTargets;
            std::copy_n(value.RTFormats,value.NumRenderTargets,desc.RTVFormats);break;
        }
        case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
            desc.DSVFormat=static_cast<const D3D12DDI_DEPTH_STENCIL_FORMAT_0084 *>(sub->pDesc)->DepthStencilFormat;break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:desc.SampleDesc=*static_cast<const DXGI_SAMPLE_DESC *>(sub->pDesc);break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_FLAGS:flags=UINT(*static_cast<const D3D12DDI_PIPELINE_STATE_FLAGS *>(sub->pDesc));break;
        case D3D12DDI_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            desc.ViewInstancingDesc=*static_cast<const D3D12DDI_VIEW_INSTANCING_DESC *>(sub->pDesc);break;
        default:return E_NOTIMPL;
        }
    }
    if(!seen.test(D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL)&&desc.DSVFormat==DXGI_FORMAT_UNKNOWN)depth.DepthEnable=FALSE;
    std::array<std::unique_ptr<Shader>,8> native;
    for(UINT i=0;i<stages.size();++i){
        const auto *source=stages[i];if(!source)continue;
        if(UINT(source->stage)!=i||source->bytecode.empty()||source->bytecode.size()>UINT_MAX||source->signature.size()>128)return E_INVALIDARG;
        auto shader=std::unique_ptr<Shader>(new Shader{&device,source->stage});
        shader->bytecode=source->bytecode;shader->signatureCount=UINT(source->signature.size());
        std::copy(source->signature.begin(),source->signature.end(),shader->signature);
        native[i]=std::move(shader);
    }
    if(streamOutput&&streamOutput->NumEntries){
        auto &geometry=native[UINT(ShaderStage::Geometry)];
        if(!geometry){geometry.reset(new Shader{&device,ShaderStage::Geometry});geometry->streamOutputOnly=true;}
        if(!projectStreamOutput(geometry->streamOutput,streamOutput->NumEntries,streamOutput->pSODeclaration,
            streamOutput->NumStrides,streamOutput->pBufferStrides,streamOutput->RasterizedStream))return E_INVALIDARG;
    }
    auto handle=[&](ShaderStage stage){return D3D12DDI_HSHADER{native[UINT(stage)].get()};};
    desc.hComputeShader=handle(ShaderStage::Compute);
    desc.hVertexShader=handle(ShaderStage::Vertex);desc.hPixelShader=handle(ShaderStage::Fragment);
    desc.hGeometryShader=handle(ShaderStage::Geometry);desc.hHullShader=handle(ShaderStage::Hull);
    desc.hDomainShader=handle(ShaderStage::Domain);desc.hMeshShader=handle(ShaderStage::Mesh);
    desc.hAmplificationShader=handle(ShaderStage::Amplification);
    LayoutState layoutState{};BlendState blendState{};DepthState depthState{};RasterizerState rasterState{};
    if(layout.NumElements){desc.hElementLayout={&layoutState};createElementLayout(h,&layout,desc.hElementLayout);}
    desc.hBlendState={&blendState};createBlendState(h,&blend,desc.hBlendState);
    desc.hDepthStencilState={&depthState};createDepthState95(h,&depth,desc.hDepthStencilState);
    desc.hRasterizerState={&rasterState};createRasterizerState102(h,&raster,desc.hRasterizerState);
    auto memory=std::unique_ptr<void,void(*)(void *)>(::operator new(sizeof(Pipeline)),[](void *p){::operator delete(p);});
    const auto status=createPipelineImpl(h,&desc,{memory.get()},flags);
    if(FAILED(status))return status;
    output=std::shared_ptr<Pipeline>(static_cast<Pipeline *>(memory.release()),[](Pipeline *p){p->~Pipeline();::operator delete(p);});
    return S_OK;
}

HRESULT APIENTRY createPipeline(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *desc,
    D3D12DDI_HPIPELINESTATE ph,D3D12DDI_HRTPIPELINESTATE runtime)
{
    RuntimeShaderCacheScope scope(static_cast<Device *>(h.pDrvPrivate),runtime);
    return createPipelineImpl(h,desc,ph,0);
}
SIZE_T APIENTRY pipelineSize99(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *d)
{ return h.pDrvPrivate&&d?sizeof(Pipeline):0; }
HRESULT APIENTRY createPipeline99(D3D12DDI_HDEVICE h,const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *desc,
    D3D12DDI_HPIPELINESTATE ph,D3D12DDI_HRTPIPELINESTATE runtime)
{
    RuntimeShaderCacheScope scope(static_cast<Device *>(h.pDrvPrivate),runtime);
    static_assert(DynamicDepthBias==D3D12DDI_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS);
    static_assert(DynamicIndexStripCut==D3D12DDI_PIPELINE_STATE_FLAG_DYNAMIC_INDEX_BUFFER_STRIP_CUT);
    return createPipelineImpl(h,desc,ph,desc?static_cast<UINT>(desc->Flags):0);
}

HRESULT APIENTRY retrieveShaderComment(D3D12DDI_HDEVICE h,D3D12DDI_HPIPELINESTATE ph,
    WCHAR *buffer,SIZE_T *characters)
{
    const auto *pipeline=static_cast<const Pipeline *>(ph.pDrvPrivate);
    if(!h.pDrvPrivate||!pipeline||pipeline->device!=h.pDrvPrivate||!pipeline->cache||!characters)return E_INVALIDARG;
    try{
        const auto &cache=*pipeline->cache;
        static constexpr const wchar_t *names[]={L"VS",L"PS",L"CS",L"GS",L"HS",L"DS",L"MS",L"AS"};
        std::wstring xml=L"<comments>";
        bool hasShader=false;
        for(std::size_t i=0;i<cache.stages.size();++i){
            const auto &stage=cache.stages[i];
            if(!stage.present||stage.bytecode.empty())continue;
            std::wstring text;
            const auto status=shaderDisassemblyText(stage.bytecode,text);
            if(FAILED(status))return status;
            hasShader=true;
            xml+=L"<shader ilsource=\"DXIL\" stage=\"";xml+=names[i];xml+=L"\"><comment><![CDATA[";
            for(std::size_t j=0;j<text.size();++j){
                if(text[j]==L']'&&j+2<text.size()&&text[j+1]==L']'&&text[j+2]==L'>'){
                    xml+=L"]]]]><![CDATA[>";j+=2;continue;
                }
                const auto c=text[j];
                xml+=(c<0x20&&c!=L'\t'&&c!=L'\n'&&c!=L'\r')||c==0xfffe||c==0xffff?L'\ufffd':c;
            }
            xml+=L"]]></comment></shader>";
        }
        if(!hasShader)return E_NOTIMPL;
        xml+=L"</comments>";
        const auto required=xml.size()+1;
        const auto available=buffer?*characters:0;
        *characters=required;
        if(!buffer||available<required)return DXGI_ERROR_MORE_DATA;
        std::memcpy(buffer,xml.c_str(),required*sizeof(WCHAR));
        return S_OK;
    }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
}
static_assert(std::is_same_v<decltype(&retrieveShaderComment),PFND3D12DDI_RETRIEVE_SHADER_COMMENT_0003>);

void APIENTRY destroyPipeline(D3D12DDI_HDEVICE h, D3D12DDI_HPIPELINESTATE ph)
{
    auto *pipeline = static_cast<Pipeline *>(ph.pDrvPrivate);
    if (pipeline && pipeline->device == h.pDrvPrivate)
        pipeline->~Pipeline();
}

void APIENTRY setPipeline(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HPIPELINESTATE ph)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    auto *pipeline = static_cast<Pipeline *>(ph.pDrvPrivate);
    if (!pipeline || pipeline->device != list->device) {
        list->error(E_INVALIDARG);
        return;
    }
    list->record([&](CommandStream &stream) {
        stream.SetPipelineState(pipeline->identity);
        bindTopologyPipeline(*list,pipeline->patch);
    });
}

void APIENTRY setDescriptorHeaps(D3D12DDI_HCOMMANDLIST lh, UINT count, D3D12DDI_HDESCRIPTORHEAP *heaps)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    ObjectId identities[2]{};
    if (count > 2 || (count && !heaps)) {
        list->error(E_INVALIDARG);
        return;
    }
    for (UINT i = 0; i < count; ++i) {
        auto *heap = static_cast<DescriptorHeap *>(heaps[i].pDrvPrivate);
        if (!heap || heap->device != list->device || !heap->mapped.object) {
            list->error(E_INVALIDARG);
            return;
        }
        identities[i] = heap->mapped.object;
    }
    list->record([&](CommandStream &stream) {
        for(UINT i=0;i<count;++i)
            if(std::find(list->descriptorHeapIdentities.begin(),list->descriptorHeapIdentities.end(),identities[i])==list->descriptorHeapIdentities.end())
                list->descriptorHeapIdentities.push_back(identities[i]);
        if(list->type!=D3D12DDI_COMMAND_LIST_TYPE_BUNDLE)
            stream.SetDescriptorHeaps(count,identities);
    });
}

void APIENTRY clearRootArguments(D3D12DDI_HCOMMANDLIST lh)
{
    if (auto *list = static_cast<CommandList *>(lh.pDrvPrivate))
        list->record([](CommandStream &stream) { stream.ClearRootArguments(); });
}

template<bool Compute>
void setRoot(D3D12DDI_HCOMMANDLIST lh, D3D12DDI_HROOTSIGNATURE rh)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    auto *root = static_cast<RootSignature *>(rh.pDrvPrivate);
    if (root && root->device != list->device) {
        list->error(E_INVALIDARG);
        return;
    }
    list->record([&](CommandStream &stream) {
        if constexpr (Compute) stream.SetComputeRootSignature(root ? root->identity : 0);
        else stream.SetGraphicsRootSignature(root ? root->identity : 0);
    });
}

void APIENTRY setComputeRoot(D3D12DDI_HCOMMANDLIST l,D3D12DDI_HROOTSIGNATURE r) { setRoot<true>(l,r); }
void APIENTRY setGraphicsRoot(D3D12DDI_HCOMMANDLIST l,D3D12DDI_HROOTSIGNATURE r) { setRoot<false>(l,r); }

#define ASB_RECORD_ADDRESS(name,method) \
void APIENTRY name(D3D12DDI_HCOMMANDLIST lh, UINT index, D3D12DDI_GPU_VIRTUAL_ADDRESS address) { \
    if (auto *list = static_cast<CommandList *>(lh.pDrvPrivate)) \
        list->record([&](CommandStream &stream) { stream.method(index,address); }); \
}
ASB_RECORD_ADDRESS(setComputeCBV,SetComputeRootConstantBufferView)
ASB_RECORD_ADDRESS(setComputeSRV,SetComputeRootShaderResourceView)
ASB_RECORD_ADDRESS(setComputeUAV,SetComputeRootUnorderedAccessView)
ASB_RECORD_ADDRESS(setGraphicsCBV,SetGraphicsRootConstantBufferView)
ASB_RECORD_ADDRESS(setGraphicsSRV,SetGraphicsRootShaderResourceView)
ASB_RECORD_ADDRESS(setGraphicsUAV,SetGraphicsRootUnorderedAccessView)
#undef ASB_RECORD_ADDRESS

void APIENTRY setComputeTable(D3D12DDI_HCOMMANDLIST lh, UINT index, D3D12DDI_GPU_DESCRIPTOR_HANDLE address)
{
    if (auto *list = static_cast<CommandList *>(lh.pDrvPrivate))
        list->record([&](CommandStream &stream) { stream.SetComputeRootDescriptorTable(index,address.ptr); });
}
void APIENTRY setGraphicsTable(D3D12DDI_HCOMMANDLIST lh, UINT index, D3D12DDI_GPU_DESCRIPTOR_HANDLE address)
{
    if (auto *list = static_cast<CommandList *>(lh.pDrvPrivate))
        list->record([&](CommandStream &stream) { stream.SetGraphicsRootDescriptorTable(index,address.ptr); });
}

template<bool Compute>
void constants(D3D12DDI_HCOMMANDLIST lh, UINT index, UINT count, const void *data, UINT offset)
{
    auto *list = static_cast<CommandList *>(lh.pDrvPrivate);
    if (!list)
        return;
    if ((count && !data) || count > 64 || offset > 64 - count) {
        list->error(E_INVALIDARG);
        return;
    }
    list->record([&](CommandStream &stream) {
        const auto *src = static_cast<const std::byte *>(data);
        for (UINT i = 0; i < count; ++i) {
            UINT value;
            std::memcpy(&value, src + i * sizeof(value), sizeof(value));
            if constexpr (Compute) stream.SetComputeRoot32BitConstant(index,value,offset+i);
            else stream.SetGraphicsRoot32BitConstant(index,value,offset+i);
        }
    });
}

void APIENTRY setComputeConstant(D3D12DDI_HCOMMANDLIST l,UINT i,UINT v,UINT o) { constants<true>(l,i,1,&v,o); }
void APIENTRY setGraphicsConstant(D3D12DDI_HCOMMANDLIST l,UINT i,UINT v,UINT o) { constants<false>(l,i,1,&v,o); }
void APIENTRY setComputeConstants(D3D12DDI_HCOMMANDLIST l,UINT i,UINT n,const void *v,UINT o) { constants<true>(l,i,n,v,o); }
void APIENTRY setGraphicsConstants(D3D12DDI_HCOMMANDLIST l,UINT i,UINT n,const void *v,UINT o) { constants<false>(l,i,n,v,o); }

} // namespace asb::ddi
