#include "clear-operations.h"
#include "native-utility-library.h"
#include "submission.h"
#define BOOL ASBWindowsBOOL
#include "native-format-record.h"
#undef BOOL
#include <algorithm>
#include <cmath>
#include <cstring>

bool MTLPixelFormatNeedsFloat2UnormBias(MTLPixelFormat format) {
    switch (format) {
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Unorm_sRGB:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRG8Unorm_sRGB:
    case MTLPixelFormatRG8Snorm:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Snorm:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
        return true;
    default:
        return false;
    }
}

namespace asb {
namespace {
void roundClearColor(MTLPixelFormat format, std::uint32_t (&bits)[4])
{
    if (format != MTLPixelFormatR16Float && format != MTLPixelFormatRG16Float &&
        format != MTLPixelFormatRGBA16Float) return;
    for (auto &word : bits) {
        const auto sign = word & 0x80000000u;
        const auto magnitude = word & 0x7fffffffu;
        if (magnitude >= 0x7f800000u) continue;
        const auto clamped = std::min(magnitude, 0x477fe000u);
        const auto exponent = clamped >> 23;
        if (exponent < 103) word = sign;
        else {
            const unsigned shift = exponent < 113 ? 113 - exponent : 0;
            word = sign | (clamped & (0xffffe000u << shift));
        }
    }
}

std::uint32_t convertUavIntegerLane(std::uint32_t bits, unsigned width, bool isSigned)
{
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    if (std::isnan(value)) return 0;
    const std::int64_t integer = value >= 0x1p63f ? INT64_MAX : value <= -0x1p63f ? INT64_MIN :
        static_cast<std::int64_t>(value);
    if (!width || width > 32) width = 32;
    if (!isSigned) {
        const auto mask = width == 32 ? UINT32_MAX : (1u << width) - 1;
        return static_cast<std::uint32_t>(std::min(integer, static_cast<std::int64_t>(mask))) & mask;
    }
    const auto capped = std::clamp(integer, static_cast<std::int64_t>(INT32_MIN),
        static_cast<std::int64_t>(INT32_MAX));
    const auto word = static_cast<std::uint32_t>(capped);
    return width == 32 ? word : std::min(word, (1u << (width - 1)) - 1);
}

bool convertUavClearColor(DXGI_FORMAT format, const DXGIFormatRecord &row, bool uintEntry,
    std::uint32_t (&bits)[4])
{
    if (uintEntry) {
        std::uint32_t original[4];
        std::memcpy(original, bits, sizeof(original));
        unsigned widths[4];
        for (unsigned i = 0; i < 4; ++i) {
            const auto channel = row.clearSwizzle[i];
            if (channel >= 4) return false;
            widths[i] = row.clearWidths[channel];
            const auto mask = ~static_cast<std::uint32_t>(UINT64_MAX << (widths[i] & 63));
            bits[i] = original[channel] & mask;
        }
        switch (format) {
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM: {
            unsigned shift = widths[0];
            for (unsigned i = 1; i < 4 && shift < 32; ++i) {
                bits[0] |= bits[i] << shift;
                shift += widths[i];
            }
            break;
        }
        default:
            break;
        }
        return true;
    }
    if (MTLPixelFormatNeedsFloat2UnormBias(row.primaryPixelFormat)) {
        for (auto &word : bits) {
            float value;
            std::memcpy(&value, &word, sizeof(value));
            value += -0x1.072c0ap-17f;
            std::memcpy(&word, &value, sizeof(word));
        }
    }
    roundClearColor(row.primaryPixelFormat, bits);
    if ((bits[0] | bits[1] | bits[2] | bits[3]) && (row.flags & 0xc0)) {
        for (unsigned i = 0; i < 4; ++i)
            bits[i] = convertUavIntegerLane(bits[i], row.clearWidths[i], (row.flags & 0x40) != 0);
    }
    return true;
}

template<class T> void constant(id<MTLArgumentEncoder> encoder, NSUInteger index, const T &value)
{
    std::memcpy([encoder constantDataAtIndex:index], &value, sizeof(value));
}
id<MTLFunction> specializedClear(id<MTLLibrary> library, const char *name, bool predicated, NSError **error)
{
    auto *constants = [MTLFunctionConstantValues new];
    const BOOL enable = predicated;
    [constants setConstantValue:&enable type:MTLDataTypeBool atIndex:28];
    const auto function = [library newFunctionWithName:[NSString stringWithUTF8String:name]
        constantValues:constants error:error];
    [constants release];
    return function;
}
bool mask(std::uint32_t x, std::uint32_t maximum, std::uint64_t bits)
{
    return x <= maximum && ((bits >> x) & 1);
}
const char *fragmentScalar(MTLPixelFormat native)
{
    const auto format = static_cast<std::uint32_t>(native);
    if (mask(format, 63, 0x50800f01c2501c02ULL) ||
        mask(format - 65, 60, 0x1004a1003a0180e1ULL) || (format - 552) < 4)
        return "float";
    if (mask(format, 63, 0x8020000200802000ULL) ||
        mask(format - 65, 60, 0x401004004000100ULL))
        return "uint";
    return "int";
}
}
ClearPipelines::~ClearPipelines()
{
    for (const auto &entry : compute_) { [entry.second.pipeline release]; [entry.second.arguments release]; }
    for (const auto &entry : render_) { [entry.second.pipeline release]; [entry.second.arguments release]; }
    for (const auto &entry : depthStencil_) [entry.second release];
    [library_ release];
}

bool ClearPipelines::loadLibrary()
{
    if (!library_) library_=newNativeUtilityLibrary(device_);
    return library_ != nil;
}

const ClearPipelines::ComputeState *ClearPipelines::compute(const char *name, bool predicated)
{
    const auto key=std::make_pair(std::string(name),predicated);
    auto found=compute_.find(key);
    if (found!=compute_.end()) return &found->second;
    if (!loadLibrary()) return nullptr;
    NSError *error=nil;
    const auto function=specializedClear(library_,name,predicated,&error);
    const auto pipeline=function ? [device_ newComputePipelineStateWithFunction:function error:&error] : nil;
    const auto arguments=function ? [function newArgumentEncoderWithBufferIndex:0] : nil;
    [function release];
    if (!pipeline || !arguments) {
        NSLog(@"ASB compute clear pipeline failed: %@",error);
        [pipeline release];[arguments release];return nullptr;
    }
    return &compute_.emplace(key,ComputeState{pipeline,arguments}).first->second;
}

bool ClearPipelines::renderTargetColor(const NativeView &view, const float (&color)[4],
    std::uint32_t (&bits)[4], MTLClearColor &native)
{
    if (view.description.format >= 192 || !view.texture) return false;
    const auto &row = formatRecord(static_cast<DXGI_FORMAT>(view.description.format));
    const unsigned kind = (row.flags & 0x40) ? 1 : (row.flags & 0x80) ? 2 : 0;
    if (!kind) {
        std::memcpy(bits, color, sizeof(bits));
        if(rgb96TextureFormat(view.description.format))bits[3]=0x3f800000u;
        roundClearColor(view.texture.pixelFormat, bits);
        float converted[4];
        std::memcpy(converted, bits, sizeof(converted));
        native = MTLClearColorMake(converted[0], converted[1], converted[2], converted[3]);
        return true;
    }
    double nativeValues[4];
    for (unsigned i = 0; i < 4; ++i) {
        const double value = std::isnan(color[i]) ? 0.0 : color[i];
        const unsigned width = row.clearWidths[i];
        if (kind == 1) {
            const double maximum = width && width < 32 ? (1u << (width - 1)) - 1 : INT32_MAX;
            const auto converted = static_cast<std::int32_t>(std::clamp(value, -maximum - 1.0, maximum));
            bits[i] = static_cast<std::uint32_t>(converted);
            nativeValues[i] = converted;
        } else {
            const double maximum = width && width < 32 ? (1u << width) - 1 : UINT32_MAX;
            bits[i] = static_cast<std::uint32_t>(std::clamp(value, 0.0, maximum));
            nativeValues[i] = bits[i];
        }
    }
    if(rgb96TextureFormat(view.description.format)){
        bits[3]=1;nativeValues[3]=1;
    }
    native = MTLClearColorMake(nativeValues[0], nativeValues[1], nativeValues[2], nativeValues[3]);
    return true;
}
const ClearPipelines::RenderState *ClearPipelines::render(const NativeView &view,
    MTLRenderPassDescriptor *pass, bool color, std::uint32_t flags, bool predicated)
{
    const auto colorFormat=color ? view.texture.pixelFormat : MTLPixelFormatInvalid;
    const auto depthFormat=pass.depthAttachment.texture ? pass.depthAttachment.texture.pixelFormat : MTLPixelFormatInvalid;
    const auto stencilFormat=pass.stencilAttachment.texture ? pass.stencilAttachment.texture.pixelFormat : MTLPixelFormatInvalid;
    RenderKey key{colorFormat,depthFormat,stencilFormat,view.texture.sampleCount,predicated,color,flags};
    auto found=render_.find(key);
    if (found!=render_.end()) return &found->second;
    if (!loadLibrary()) return nullptr;
    const char *fragment;
    if (color) {
        const auto *scalar=fragmentScalar(colorFormat);
        fragment=!std::strcmp(scalar,"float") ? "clearTextureFloat" :
            !std::strcmp(scalar,"uint") ? "clearTextureUnsignedInteger" : "clearTextureSignedInteger";
    } else {
        fragment=flags==3 ? "clearTextureDepthStencil" : (flags&1) ? "clearTextureDepth" : "clearTextureStencil";
    }
    NSError *error=nil;
    const auto vertex=[library_ newFunctionWithName:@"fullscreenVertex"];
    const auto pixel=specializedClear(library_,fragment,predicated,&error);
    if (!vertex || !pixel) { [vertex release];[pixel release];return nullptr; }
    const auto arguments=[pixel newArgumentEncoderWithBufferIndex:0];
    auto descriptor=[MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction=vertex;
    descriptor.fragmentFunction=pixel;
    descriptor.rasterSampleCount=view.texture.sampleCount;
    descriptor.inputPrimitiveTopology=MTLPrimitiveTopologyClassTriangle;
    descriptor.colorAttachments[0].pixelFormat=colorFormat;
    descriptor.depthAttachmentPixelFormat=depthFormat;
    descriptor.stencilAttachmentPixelFormat=stencilFormat;
    const auto pipeline=[device_ newRenderPipelineStateWithDescriptor:descriptor error:&error];
    [descriptor release];[vertex release];[pixel release];
    if (!pipeline || !arguments) {
        NSLog(@"ASB render clear pipeline failed: %@",error);
        [pipeline release];[arguments release];return nullptr;
    }
    return &render_.emplace(key,RenderState{pipeline,arguments}).first->second;
}

id<MTLDepthStencilState> ClearPipelines::depthStencil(std::uint32_t flags)
{
    auto found = depthStencil_.find(flags);
    if (found != depthStencil_.end()) return found->second;
    auto descriptor = [MTLDepthStencilDescriptor new];
    descriptor.depthWriteEnabled = (flags & 1) != 0;
    descriptor.depthCompareFunction = MTLCompareFunctionAlways;
    if (flags & 2) {
        auto stencil = [MTLStencilDescriptor new];
        stencil.stencilCompareFunction = MTLCompareFunctionAlways;
        stencil.stencilFailureOperation = MTLStencilOperationReplace;
        stencil.depthFailureOperation = MTLStencilOperationReplace;
        stencil.depthStencilPassOperation = MTLStencilOperationReplace;
        stencil.readMask = 0xff;
        stencil.writeMask = 0xff;
        descriptor.frontFaceStencil = stencil;
        descriptor.backFaceStencil = stencil;
        [stencil release];
    }
    auto state = [device_ newDepthStencilStateWithDescriptor:descriptor];
    [descriptor release];
    if (state) depthStencil_.emplace(flags, state);
    return state;
}
bool ClearPipelines::encodeAttachment(id<MTLCommandBuffer> submission, MTLRenderPassDescriptor *pass,
    const NativeView &view, bool color, std::uint32_t flags, const std::uint32_t (&bits)[4],
    std::uint32_t stencil, const std::vector<MTLScissorRect> &scissors,
    id<MTLFence> fence, bool wait, id<MTLBuffer> predicate, NativeTransientStorage &storage, bool &encoded,
    NativeUtilityEncoding *batch,NSUInteger firstLayer)
{
    encoded=false;
    if (!view.texture || !view.renderLayers || view.renderLayers>UINT32_MAX/6) return false;
    if (std::none_of(scissors.begin(),scissors.end(),
        [](const auto &s){return s.width && s.height;})) return true;
    const auto *state=render(view,pass,color,flags,predicate!=nil);
    const auto depthState=color ? nil : depthStencil(flags);
    if (!state || (!color && !depthState)) return false;
    const auto parameters=storage.allocate(device_,state->arguments.encodedLength,state->arguments.alignment);
    if (!parameters.buffer) return false;
    [state->arguments setArgumentBuffer:parameters.buffer offset:parameters.offset];
    const std::uint32_t op=0; // captured 64-bit value is 1 for execution, 0 for skip
    if (color) {
        constant(state->arguments,0,bits);
        constant(state->arguments,1,op);
        if (predicate) [state->arguments setBuffer:predicate offset:0 atIndex:2];
    } else {
        constant(state->arguments,0,bits[0]);
        constant(state->arguments,1,stencil);
        constant(state->arguments,2,op);
        if (predicate) [state->arguments setBuffer:predicate offset:0 atIndex:3];
    }
    const bool continuing=batch&&batch->renderEncoder;
    const auto encoder=continuing?batch->renderEncoder:[submission renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return false;
    if(batch)batch->renderEncoder=encoder;
    if (wait&&!continuing) [encoder waitForFence:fence beforeStages:MTLRenderStageVertex];
    [encoder setRenderPipelineState:state->pipeline];
    [encoder setCullMode:MTLCullModeNone];
    [encoder setFragmentBuffer:parameters.buffer offset:parameters.offset atIndex:0];
    if (predicate) [encoder useResource:predicate usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    const auto width=batch?std::max<NSUInteger>(1,batch->attachment.width>>batch->level):view.texture.width;
    const auto height=batch?std::max<NSUInteger>(1,batch->attachment.height>>batch->level):view.texture.height;
    const MTLViewport viewport{0,0,double(width),double(height),0,1};
    [encoder setViewport:viewport];
    if (!color) {
        [encoder setDepthStencilState:depthState];
        if (flags&2) [encoder setStencilReferenceValue:stencil];
    }
    for (const auto &scissor : scissors) {
        if (!scissor.width || !scissor.height) continue;
        [encoder setScissorRect:scissor];
        // Actual fullscreenVertex consumes six vertex IDs per layer and
        // derives render_target_array_index as vertexID/6.
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6*firstLayer
            vertexCount:6*view.renderLayers instanceCount:1];
    }
    if(!batch){
        [encoder updateFence:fence afterStages:MTLRenderStageFragment];
        [encoder endEncoding];
    }
    encoded=true;
    return true;
}

bool ClearPipelines::encodeUAV(id<MTLCommandBuffer> submission, const NativeView &view,
    const BufferResource *buffer, const std::uint32_t (&values)[4], bool uintEntry,
    const std::vector<MTLScissorRect> &scissors, id<MTLFence> fence, bool wait,
    id<MTLBuffer> predicate, NativeTransientStorage &storage, bool &encoded,NativeUtilityEncoding &batch,id<MTLTexture> root)
{
    encoded=false;
    const auto &d=view.description;
    if (d.kind!=ViewKind::UnorderedAccess || !submission || d.format>=192) return false;
    const bool zero=!(values[0]|values[1]|values[2]|values[3]);
    const bool typed=buffer && (view.record[2]>>63);
    const auto length=static_cast<std::uint32_t>(view.record[2]);
    const auto format=samplerFeedbackFormat(d.format)?DXGI_FORMAT_R32_UINT:static_cast<DXGI_FORMAT>(d.format);
    const auto &row=formatRecord(format);
    const std::uint32_t op=0;

    if (buffer && (!typed || (d.format==DXGI_FORMAT_R32_UINT && uintEntry) ||
        (zero && view.record[0]%4==0 && length%4==0 && scissors.empty()))) {
        const auto native=buffer->native;
        if (!native || !length) return length==0;
        const auto address=view.record[0];
        if (address<native.gpuAddress) return false;
        const auto offset=address-native.gpuAddress;
        if (offset<buffer->baseOffset || offset%4 || length%4 ||
            offset-buffer->baseOffset>buffer->length || length>buffer->length-(offset-buffer->baseOffset))
            return false;
        const auto words=length/4;
        const std::vector<MTLScissorRect> full{{0,0,words,1}};
        const auto &rectangles=scissors.empty()?full:scissors;
        const bool repeatedByte=!predicate && values[0]==(values[0]&0xffu)*0x01010101u;
        const auto *state=repeatedByte?nullptr:compute("clearBuffer",predicate!=nil);
        if (!repeatedByte && !state) return false;
        for (const auto &rect:rectangles) {
            const auto first=std::min<NSUInteger>(rect.x,words);
            const auto count=std::min<NSUInteger>(rect.width,words-first);
            if (!count) continue;
            if (repeatedByte) {
                batch.finish();
                auto encoder=[submission blitCommandEncoder];
                if (!encoder) return false;
                if (wait) [encoder waitForFence:fence];
                [encoder fillBuffer:native range:NSMakeRange(offset+first*4,count*4)
                    value:static_cast<std::uint8_t>(values[0])];
                [encoder updateFence:fence];[encoder endEncoding];
            } else {
                const auto params=storage.allocate(device_,state->arguments.encodedLength,state->arguments.alignment);
                if (!params.buffer) return false;
                [state->arguments setArgumentBuffer:params.buffer offset:params.offset];
                const std::uint64_t sizeInWords=count;
                constant(state->arguments,0,sizeInWords);
                [state->arguments setBuffer:native offset:offset+first*4 atIndex:1];
                constant(state->arguments,2,values[0]);
                if (predicate) [state->arguments setBuffer:predicate offset:0 atIndex:3];
                constant(state->arguments,4,op);
                auto encoder=batch.compute(submission,wait);
                if (!encoder) return false;
                [encoder setComputePipelineState:state->pipeline];
                [encoder setBuffer:params.buffer offset:params.offset atIndex:0];
                [encoder useResource:native usage:MTLResourceUsageWrite];
                if (predicate) [encoder useResource:predicate usage:MTLResourceUsageRead];
                [encoder dispatchThreads:MTLSizeMake((count+3)/4,1,1) threadsPerThreadgroup:
                    MTLSizeMake(std::min<NSUInteger>(state->pipeline.maxTotalThreadsPerThreadgroup,64),1,1)];
            }
            encoded=true;wait=true;
        }
        return true;
    }

    NativeView aliasView;
    aliasView.description=view.description;
    aliasView.renderLayers=view.renderLayers;
    aliasView.depthPlane=view.depthPlane;
    if (!view.texture) return false;
    auto nativeFormat=view.texture.pixelFormat;
    if (uintEntry && !(buffer && zero) && ((row.flags&0xc0)==0 || (row.flags&0x40))) {
        const auto &alias=formatRecord(static_cast<DXGI_FORMAT>(row.integerClearFormat));
        if (!alias.primaryPixelFormat) return false;
        nativeFormat=static_cast<MTLPixelFormat>(alias.primaryPixelFormat);
    }
    std::uint32_t bits[4];
    std::memcpy(bits,values,sizeof(bits));
    if (!convertUavClearColor(format,row,uintEntry,bits)) return false;
    if(!buffer&&!view.backing&&root&&root.textureType==MTLTextureType2DArray&&root.sampleCount==1&&
        !view.depthPlane&&d.firstMip<root.mipmapLevelCount&&d.firstSlice<root.arrayLength&&
        view.renderLayers<=root.arrayLength-d.firstSlice&&root.arrayLength<=UINT32_MAX/6&&
        view.texture.width==std::max<NSUInteger>(1,root.width>>d.firstMip)&&
        view.texture.height==std::max<NSUInteger>(1,root.height>>d.firstMip)){
        if(batch.prepareColorArray(root,d.firstMip,nativeFormat)){
            aliasView.texture=[view.texture retain];
            if(aliasView.texture.pixelFormat!=nativeFormat){
                [aliasView.texture release];
                aliasView.texture=[batch.attachment retain];
            }
            const std::vector<MTLScissorRect> full{{0,0,view.texture.width,view.texture.height}};
            return encodeAttachment(submission,batch.pass,aliasView,true,0,bits,0,scissors.empty()?full:scissors,
                fence,wait,predicate,storage,encoded,&batch,d.firstSlice);
        }
    }
    if(nativeFormat!=view.texture.pixelFormat)
        aliasView.texture=[view.texture newTextureViewWithPixelFormat:nativeFormat];
    else aliasView.texture=[view.texture retain];
    const auto texture=aliasView.texture;
    if (!texture) return false;
    const auto bias=buffer?(view.record[2]>>32)&0xff:0;
    if (bias>texture.width) return false;
    const auto width=texture.width-bias;
    const std::vector<MTLScissorRect> full{{0,0,width,texture.height}};
    const auto &rectangles=scissors.empty()?full:scissors;
    if (buffer) {
        const auto floatFormat=!std::strcmp(fragmentScalar(texture.pixelFormat),"float");
        const auto *state=compute(floatFormat?"clearTextureBufferFloat":"clearTextureBufferInteger",predicate!=nil);
        if (!state || texture.textureType!=MTLTextureTypeTextureBuffer) return false;
        for (const auto &r:rectangles) {
            const auto first=std::min<NSUInteger>(r.x,width);
            const auto count=std::min<NSUInteger>(r.width,width-first);
            if (!count) continue;
            const auto params=storage.allocate(device_,state->arguments.encodedLength,state->arguments.alignment);
            if (!params.buffer) return false;
            [state->arguments setArgumentBuffer:params.buffer offset:params.offset];
            constant(state->arguments,0,bits);
            [state->arguments setTexture:texture atIndex:1];
            const auto texel=static_cast<std::uint32_t>(first+bias);
            constant(state->arguments,2,texel);
            constant(state->arguments,3,op);
            if (predicate) [state->arguments setBuffer:predicate offset:0 atIndex:4];
            auto encoder=batch.compute(submission,wait);
            if (!encoder) return false;
            [encoder setComputePipelineState:state->pipeline];
            [encoder setBuffer:params.buffer offset:params.offset atIndex:0];
            [encoder useResource:texture usage:MTLResourceUsageWrite];
            if (predicate) [encoder useResource:predicate usage:MTLResourceUsageRead];
            [encoder dispatchThreads:MTLSizeMake(count,1,1) threadsPerThreadgroup:
                MTLSizeMake(std::min<NSUInteger>(state->pipeline.maxTotalThreadsPerThreadgroup,64),1,1)];
            encoded=true;wait=true;
        }
        return true;
    }
    batch.finish();
    auto *pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetArrayLength=aliasView.renderLayers;
    auto attachment=pass.colorAttachments[0];
    attachment.texture=texture;
    attachment.depthPlane=aliasView.depthPlane;
    attachment.loadAction=MTLLoadActionLoad;
    attachment.storeAction=MTLStoreActionStore;
    return encodeAttachment(submission,pass,aliasView,true,0,bits,0,rectangles,fence,wait,predicate,storage,encoded);
}
} // namespace asb
