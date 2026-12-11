#include <metal_stdlib>
using namespace metal;

constant bool resolvePredication [[function_constant(27)]];
constant bool resolveSourceDepth [[function_constant(29)]];
constant bool resolveSourceUnsigned [[function_constant(30)]];
constant bool resolveSourceSigned [[function_constant(31)]];
constant bool resolveSourceFloat [[function_constant(32)]];
constant uint resolveMode [[function_constant(33)]];

struct ResolveArgs {
    uint2 offset [[id(0)]];
    uint operation [[id(1)]];
    constant ulong *predicate [[id(2)]];
};

static uint2 resolveCoordinate(float4 position,constant ResolveArgs &args)
{
    if(resolvePredication&&((*args.predicate==0)==(args.operation==0)))discard_fragment();
    return uint2(position.xy)+args.offset;
}

template<typename T>
static vec<T,4> readSample(texture2d_ms<T,access::read> source,uint2 pixel,uint sample)
{
    return source.read(pixel,sample);
}

static float4 readSample(depth2d_ms<float,access::read> source,uint2 pixel,uint sample)
{
    return float4(source.read(pixel,sample));
}

template<typename T>
static T sumSamples(T left,T right)
{
    return left+right;
}

static int4 sumSamples(int4 left,int4 right)
{
    return as_type<int4>(as_type<uint4>(left)+as_type<uint4>(right));
}

template<typename Value,typename Scalar,typename Texture>
static Value resolveSamples(Texture source,uint2 pixel,Scalar greatest,Scalar least)
{
    const uint samples=source.get_num_samples();
    if(resolveMode==0){
        Value value(0);
        for(uint i=0;i<samples;++i)value=sumSamples(value,readSample(source,pixel,i));
        return value/Scalar(samples);
    }
    if(resolveMode==1){
        Value value(greatest);
        for(uint i=0;i<samples;++i)value=min(value,readSample(source,pixel,i));
        return value;
    }
    Value value(least);
    for(uint i=0;i<samples;++i)value=max(value,readSample(source,pixel,i));
    return value;
}

static float4 resolveFloatSource(texture2d_ms<float,access::read> color,depth2d_ms<float,access::read> depth,
    uint2 pixel)
{
    if(resolveSourceFloat)return resolveSamples<float4>(color,pixel,FLT_MAX,-FLT_MAX);
    if(resolveSourceDepth)return resolveSamples<float4>(depth,pixel,FLT_MAX,-FLT_MAX);
    return float4(0);
}

fragment float4 resolveTextureFloat(float4 position [[position]],
    texture2d_ms<float,access::read> color [[texture(0),function_constant(resolveSourceFloat)]],
    depth2d_ms<float,access::read> depth [[texture(0),function_constant(resolveSourceDepth)]],
    constant ResolveArgs &args [[buffer(0)]])
{
    return resolveFloatSource(color,depth,resolveCoordinate(position,args));
}

struct ResolvedDepth {float value [[depth(any)]];};
struct ResolvedStencil {uint value [[stencil]];};

fragment ResolvedDepth resolveTextureDepth(float4 position [[position]],
    texture2d_ms<float,access::read> color [[texture(0),function_constant(resolveSourceFloat)]],
    depth2d_ms<float,access::read> depth [[texture(0),function_constant(resolveSourceDepth)]],
    constant ResolveArgs &args [[buffer(0)]])
{
    return {resolveFloatSource(color,depth,resolveCoordinate(position,args)).x};
}

fragment int4 resolveTextureSignedInteger(float4 position [[position]],
    texture2d_ms<int,access::read> color [[texture(0),function_constant(resolveSourceSigned)]],
    constant ResolveArgs &args [[buffer(0)]])
{
    const uint2 pixel=resolveCoordinate(position,args);
    return resolveSourceSigned?resolveSamples<int4>(color,pixel,INT_MAX,INT_MIN):int4(0);
}

fragment uint4 resolveTextureUnsignedInteger(float4 position [[position]],
    texture2d_ms<uint,access::read> color [[texture(0),function_constant(resolveSourceUnsigned)]],
    constant ResolveArgs &args [[buffer(0)]])
{
    const uint2 pixel=resolveCoordinate(position,args);
    return resolveSourceUnsigned?resolveSamples<uint4>(color,pixel,UINT_MAX,0u):uint4(0);
}

fragment ResolvedStencil resolveTextureStencil(float4 position [[position]],
    texture2d_ms<uint,access::read> color [[texture(0),function_constant(resolveSourceUnsigned)]],
    constant ResolveArgs &args [[buffer(0)]])
{
    const uint2 pixel=resolveCoordinate(position,args);
    return {resolveSourceUnsigned?resolveSamples<uint4>(color,pixel,UINT_MAX,0u).x:0u};
}

fragment ResolvedDepth copyMultisampleDepth(float4 position [[position]],uint sample [[sample_id]],
    depth2d_ms<float,access::read> depth [[texture(0)]],constant ResolveArgs &args [[buffer(0)]])
{
    return {depth.read(resolveCoordinate(position,args),sample)};
}

fragment ResolvedStencil copyMultisampleStencil(float4 position [[position]],uint sample [[sample_id]],
    texture2d_ms<uint,access::read> stencil [[texture(0)]],constant ResolveArgs &args [[buffer(0)]])
{
    return {stencil.read(resolveCoordinate(position,args),sample).x};
}

struct VisibilityRange {ushort first,last;};

kernel void resolveVisibilityQuery(uint index [[thread_position_in_grid]],constant uint &count [[buffer(3)]],
    constant ulong *slices [[buffer(4)]],constant VisibilityRange *ranges [[buffer(5)]])
{
    if(index>=count)return;
    const auto range=ranges[index];
    ulong value=0;
    if(range.last!=0xffff){
        value=reinterpret_cast<device const ulong *>(slices[range.first])[index];
        for(uint i=uint(range.first)+1;i<range.last;++i)
            value+=reinterpret_cast<device const ulong *>(slices[i])[index];
    }
    reinterpret_cast<device ulong *>(slices[0])[index]=value;
}

struct ColorBlitArgs {
    float4 mapping [[id(0)]];
    uint opaque [[id(1)]];
    constant ulong *predicate [[id(2)]];
};

fragment float4 blitColor(float4 position [[position]], texture2d<float> source [[texture(0)]],
    constant ColorBlitArgs &args [[buffer(0)]])
{
    if(resolvePredication&&!*args.predicate)discard_fragment();
    constexpr sampler sampleColor(coord::normalized,address::clamp_to_edge,filter::linear);
    float4 color=source.sample(sampleColor,position.xy*args.mapping.xy+args.mapping.zw);
    if(args.opaque)color.a=1.0f;
    return color;
}
