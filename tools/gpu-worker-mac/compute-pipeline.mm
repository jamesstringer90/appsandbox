#include "compute-pipeline.h"

#include "metal-state-conversions.h"

namespace asb {

id<MTLComputePipelineState> NativeComputePipeline::modernStateForDispatch(const MetalDevice &device)
{
    std::lock_guard<std::mutex> lock(modernMutex_);
    if(modernAttempted_)return modernState_;
    modernAttempted_=true;
    auto compiler=device.modernCompiler();
    if(!compiler||!modernShader)return nil;
    auto function=[MTL4LibraryFunctionDescriptor new];
    function.library=modernShader->library;
    function.name=[NSString stringWithUTF8String:modernShader->functionName.c_str()];
    auto descriptor=[MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor=function;
    [function release];
    if(modernShader->inlineRayQueryFilterLibrary){
        auto filter=modernShader->newInlineRayQueryFilterDescriptor();
        if(!filter){[descriptor release];return nil;}
        auto links=[MTL4StaticLinkingDescriptor new];
        links.privateFunctionDescriptors=@[filter];
        descriptor.staticLinkingDescriptor=links;
        [links release];[filter release];
    }
    NSError *error=nil;
    modernState_=[compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    [descriptor release];
    if(!modernState_&&error)NSLog(@"ASB native Metal4 compute pipeline: %@",error);
    modernShader.reset();
    return modernState_;
}

std::shared_ptr<NativeComputePipeline> NativeComputePipeline::queryCompanion(const MetalDevice &device)
{
    std::lock_guard<std::mutex> lock(queryMutex_);
    if(querySource){
        try{
            auto instrumented=std::make_shared<ShaderSource>(ShaderSource{querySource->stage,querySource->queryBytecode,{},0});
            instrumented->usesAtomic64=querySource->usesAtomic64;
            std::uint32_t error=0;
            queryPipeline_=createComputePipeline(device,std::move(instrumented),root->queryRoot,error);
        }catch(const std::bad_alloc &){}
        querySource.reset();
    }
    return queryPipeline_;
}

std::shared_ptr<NativeComputePipeline> createComputePipeline(const MetalDevice &device,
    std::shared_ptr<const ShaderSource> sourcePtr,std::shared_ptr<NativeRootSignature> root,std::uint32_t &error)
{
    if(!sourcePtr)return nullptr;
    const auto &source=*sourcePtr;
    if (source.stage != ShaderStage::Compute || !root || !root->compilerRoot ||
        root->isLocal() || source.bytecode.empty() || (source.usesAtomic64&&!root->atomic64Lock))
        return nullptr;
    auto pipeline = std::make_shared<NativeComputePipeline>();
    pipeline->root = std::move(root);
    pipeline->usesInlineRaytracing=shaderUsesInlineRaytracing(source.bytecode);
    pipeline->usesAtomic64=source.usesAtomic64;
    // Keep the compiler's explicit raw-resource bounds and sampler
    // emulation settings aligned with the independent descriptor records.
    ShaderCompileSettings settings{IRShaderStageCompute,
        static_cast<IRGPUFamily>(FindMaximumGPUFamily(device.native())),
        pipeline->root->compilerRoot, nullptr,
        nativeCompilerCompatibility(device.native())};
    settings.rootKey=&pipeline->root->cacheKey;
    auto shader = compileShader(device, source.bytecode.data(),
        static_cast<std::uint32_t>(source.bytecode.size()), settings, error);
    if (!shader)
        return nullptr;
    id<MTLFunction> function=shader->newPrimaryFunction();
    if (!function)
        return nullptr;
    NSError *nativeError = nil;
    if(shader->inlineRayQueryFilterLibrary){
        auto filter=shader->newInlineRayQueryFilterFunction();
        if(!filter){[function release];return nullptr;}
        auto links=[MTLLinkedFunctions new];links.privateFunctions=@[filter];
        auto descriptor=[MTLComputePipelineDescriptor new];
        descriptor.computeFunction=function;descriptor.linkedFunctions=links;
        pipeline->state=[device.native() newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:&nativeError];
        [descriptor release];[links release];[filter release];
    }else pipeline->state = [device.native() newComputePipelineStateWithFunction:function error:&nativeError];
    [function release];
    if (!pipeline->state)
        return nullptr;
    pipeline->threadsPerGroup = shader->threadsPerGroup;
    const auto size = pipeline->threadsPerGroup;
    if (size.width * size.height * size.depth > pipeline->state.maxTotalThreadsPerThreadgroup)
        return nullptr;
    if(device.modernCompiler())pipeline->modernShader=shader;
    if(pipeline->root->queryRoot&&!source.queryBytecode.empty())
        pipeline->querySource=std::move(sourcePtr);
    return pipeline;
}

} // namespace asb
