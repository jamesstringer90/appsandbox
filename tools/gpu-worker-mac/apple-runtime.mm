// Apple's unmodified public runtime companion owns its draw-argument ABI.
// It explicitly requires ARC for the Objective-C implementation.
#import <Metal/Metal.h>
#define IR_PRIVATE_IMPLEMENTATION
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>

// The independent owner's indirect path needs the same native uniforms and
// threadgroup sizes as the public direct draw helpers. Invoke their exact
// internal Apple runtime functions here rather than reimplementing the math.
extern "C" bool asbTessellationIndirectConfiguration(IRRuntimePrimitiveType primitive,
    MTLIndexType indexType,bool indexed,const IRRuntimeTessellationPipelineConfig *tessellation,
    IRRuntimeDrawInfo *info,MTLSize *objectThreads,MTLSize *meshThreads,
    std::uint32_t *minimumVertices,std::uint32_t *overlap)
{
    if(!info||!objectThreads||!meshThreads||!minimumVertices||!overlap||!tessellation)return false;
    if(!tessellation->hsMaxPatchesPerObjectThreadgroup||!tessellation->hsInputControlPointCount||
        !tessellation->hsMaxObjectThreadsPerThreadgroup||!tessellation->gsMaxInputPrimitivesPerMeshThreadgroup)return false;
    *info=IRRuntimeCalculateDrawInfoForGSTSEmulation(primitive,indexType,tessellation->outputPrimitiveType,
        tessellation->gsMaxInputPrimitivesPerMeshThreadgroup,tessellation->hsMaxPatchesPerObjectThreadgroup,
        tessellation->hsInputControlPointCount,tessellation->hsMaxObjectThreadsPerThreadgroup,tessellation->gsInstanceCount);
    std::uint32_t object=0,mesh=0;
    IRRuntimeCalculateThreadgroupSizeForTessellationAndGeometry(tessellation->hsMaxPatchesPerObjectThreadgroup,
        tessellation->hsMaxObjectThreadsPerThreadgroup,tessellation->gsMaxInputPrimitivesPerMeshThreadgroup,&object,&mesh);
    *minimumVertices=tessellation->hsInputControlPointCount;
    if(!indexed)info->indexType=kIRNonIndexedDraw;
    *overlap=IRRuntimePrimitiveTypeVertexOverlap(primitive);
    *objectThreads=MTLSizeMake(object,1,1);*meshThreads=MTLSizeMake(mesh,1,1);
    return info->objectThreadgroupVertexStride && object && mesh && *minimumVertices;
}
