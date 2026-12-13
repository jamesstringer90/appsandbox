#include <metal_stdlib>
using namespace metal;
struct TrianglePositions { packed_float3 p[3]; uint valid; };
static_assert(sizeof(TrianglePositions)==40,"per-primitive input");
static inline float edgeFunction(float2 a,float2 b)
{
    const float x=a.x*b.y,y=a.y*b.x;
    return (x-y)+(fma(a.x,b.y,-x)-fma(a.y,b.x,-y));
}

static inline bool inclusiveEdge(float2 a,float2 b,bool positiveWinding)
{
    if(!positiveWinding){
        const float2 saved=a;a=b;b=saved;
    }
    return b.y<a.y||(b.y==a.y&&b.x<a.x);
}

static inline bool closedEdgeOwner(const device TrianglePositions &positions,float3 origin,float3 direction,float2 bary)
{
    if(bary.x!=0.0f&&bary.y!=0.0f&&bary.x+bary.y!=1.0f)return true;
    const float3 a=float3(positions.p[0]);
    const float3 b=float3(positions.p[1]);
    const float3 c=float3(positions.p[2]);
    const auto mag=abs(direction);
    const uint z=mag.z>=max(mag.x,mag.y)?2u:mag.y>=mag.x?1u:0u;
    if(direction[z]==0.0f||!isfinite(direction[z]))return true;
    const uint x=(z+1)%3,y=(z+2)%3;
    const float2 shear=float2(direction[x],direction[y])/direction[z];
    const float3 triangleVertices[3]={a,b,c};
    const float3 largest=max(max(abs(a),abs(b)),max(abs(c),abs(origin)));
    const float scale=max(largest.x,max(largest.y,largest.z));
    int exponent=0;
    frexp(scale,exponent);
    const int shift=clamp(-exponent,-120,120);
    float2 point[3];
    for(uint i=0;i<3;++i){
        const float3 d=ldexp(triangleVertices[i],shift)-ldexp(origin,shift);
        point[i]=fma(-shear,float2(d[z]),float2(d[x],d[y]));
    }
    const float u=edgeFunction(point[1],point[2]);
    const float v=edgeFunction(point[2],point[0]);
    const float w=edgeFunction(point[0],point[1]);
    const float det=u+v+w;
    if(det==0.0f||!isfinite(det))return true;
    const bool positive=det>0.0f;
    return (u!=0.0f||inclusiveEdge(point[1],point[2],positive))&&
           (v!=0.0f||inclusiveEdge(point[2],point[0],positive))&&
           (w!=0.0f||inclusiveEdge(point[0],point[1],positive));
}

extern "C" bool asbTriangleMayIntersect(const device uchar *primitiveData,float3 origin,float3 direction,float2 barycentrics)
{
    const auto positions=reinterpret_cast<const device TrianglePositions *>(primitiveData);
    return !positions||!positions->valid||closedEdgeOwner(*positions,origin,direction,barycentrics);
}

#if defined(ASB_INLINE_RAY_QUERY_FILTER)
#include <metal_raytracing>
using namespace metal::raytracing;

extern "C" [[visible]] bool asb_next_intersection_query_instancing_triangle_data(__metal_intersection_query_t query)
{
    constexpr uint tags=_build_intersection_flags(instancing{},triangle_data{});
    while(__metal_next_intersection_query(tags,query,0)){
        if(static_cast<intersection_type>(__metal_get_candidate_intersection_type_intersection_query(tags,query))!=intersection_type::triangle)return true;
        if(asbTriangleMayIntersect(static_cast<const device uchar *>(__metal_get_candidate_primitive_data_intersection_query(tags,query)),
            __metal_get_candidate_ray_origin_intersection_query(tags,query),__metal_get_candidate_ray_direction_intersection_query(tags,query),
            __metal_get_candidate_triangle_barycentric_coord_intersection_query(tags,query)))return true;
    }
    return false;
}
#endif
