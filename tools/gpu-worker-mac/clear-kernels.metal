#include <metal_stdlib>
using namespace metal;

constant bool clearPredication [[function_constant(28)]];

static bool clearAllowed(constant ulong *predicate,uint operation)
{
    return !clearPredication||((*predicate!=0)==(operation==0));
}

struct BufferClearArgs {
    ulong count [[id(0)]];
    device uint *target [[id(1)]];
    uint value [[id(2)]];
    constant ulong *predicate [[id(3)]];
    uint operation [[id(4)]];
};

kernel void clearBuffer(uint tid [[thread_position_in_grid]],constant BufferClearArgs &args [[buffer(0)]])
{
    if(!clearAllowed(args.predicate,args.operation))return;
    const uint first=tid*4;
    const ulong remaining=args.count-first;
    if(remaining>=4){
        device uint *output=args.target+first;
        output[0]=args.value;output[1]=args.value;output[2]=args.value;output[3]=args.value;
    }else{
        for(uint i=0;i<remaining;++i)args.target[first+i]=args.value;
    }
}

template<typename Sample,typename Vector>
struct TextureBufferClearArgs {
    Vector value [[id(0)]];
    texture_buffer<Sample,access::write> target [[id(1)]];
    uint first [[id(2)]];
    uint operation [[id(3)]];
    constant ulong *predicate [[id(4)]];
};

kernel void clearTextureBufferInteger(constant TextureBufferClearArgs<uint,uint4> &args [[buffer(0)]],
    uint tid [[thread_position_in_grid]])
{
    if(clearAllowed(args.predicate,args.operation))args.target.write(args.value,args.first+tid);
}

kernel void clearTextureBufferFloat(constant TextureBufferClearArgs<float,float4> &args [[buffer(0)]],
    uint tid [[thread_position_in_grid]])
{
    if(clearAllowed(args.predicate,args.operation))args.target.write(args.value,args.first+tid);
}

struct FullscreenVertex {
    float4 position [[position]];
    uint layer [[render_target_array_index]];
};

vertex FullscreenVertex fullscreenVertex(uint vid [[vertex_id]])
{
    constexpr float2 corners[]={{-1,-1},{1,-1},{-1,1},{1,-1},{1,1},{-1,1}};
    return {float4(corners[vid%6],0,1),vid/6};
}

template<typename T>
struct ColorClearArgs {
    T value [[id(0)]];
    uint operation [[id(1)]];
    constant ulong *predicate [[id(2)]];
};

template<typename T>
static T clearColor(constant ColorClearArgs<T> &args)
{
    if(!clearAllowed(args.predicate,args.operation))discard_fragment();
    return args.value;
}

fragment float4 clearTextureFloat(constant ColorClearArgs<float4> &args [[buffer(0)]])
{
    return clearColor(args);
}

fragment int4 clearTextureSignedInteger(constant ColorClearArgs<int4> &args [[buffer(0)]])
{
    return clearColor(args);
}

fragment uint4 clearTextureUnsignedInteger(constant ColorClearArgs<uint4> &args [[buffer(0)]])
{
    return clearColor(args);
}

struct DepthStencilClearArgs {
    float depth [[id(0)]];
    uint stencil [[id(1)]];
    uint operation [[id(2)]];
    constant ulong *predicate [[id(3)]];
};

struct DepthClearOutput {float depth [[depth(any)]];};
struct StencilClearOutput {uint stencil [[stencil]];};
struct DepthStencilClearOutput {float depth [[depth(any)]];uint stencil [[stencil]];};

fragment DepthClearOutput clearTextureDepth(constant DepthStencilClearArgs &args [[buffer(0)]])
{
    if(!clearAllowed(args.predicate,args.operation))discard_fragment();
    return {args.depth};
}

fragment StencilClearOutput clearTextureStencil(constant DepthStencilClearArgs &args [[buffer(0)]])
{
    if(!clearAllowed(args.predicate,args.operation))discard_fragment();
    return {args.stencil};
}

fragment DepthStencilClearOutput clearTextureDepthStencil(constant DepthStencilClearArgs &args [[buffer(0)]])
{
    if(!clearAllowed(args.predicate,args.operation))discard_fragment();
    return {args.depth,args.stencil};
}
