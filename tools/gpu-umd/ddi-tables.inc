// WDK 10.0.26100.0. Each unconnected entry returns an explicit error.
// Replace these entries individually with the real implementation.

D3D12DDI_DEVICE_FUNCS_CORE_0088 deviceTable()
{
    D3D12DDI_DEVICE_FUNCS_CORE_0088 table{};
    table.pfnCheckFormatSupport = &checkFormat;
    table.pfnCheckMultisampleQualityLevels = &checkMultisample;
    table.pfnGetMipPacking = &getMipPacking;
    table.pfnCalcPrivateElementLayoutSize = &elementLayoutSize;
    table.pfnCreateElementLayout = &createElementLayout;
    table.pfnDestroyElementLayout = &destroyElementLayout;
    table.pfnCalcPrivateBlendStateSize = &blendStateSize;
    table.pfnCreateBlendState = &createBlendState;
    table.pfnDestroyBlendState = &destroyBlendState;
    table.pfnCalcPrivateDepthStencilStateSize = &depthStateSize;
    table.pfnCreateDepthStencilState = &createDepthState;
    table.pfnDestroyDepthStencilState = &destroyDepthState;
    table.pfnCalcPrivateRasterizerStateSize = &rasterizerStateSize;
    table.pfnCreateRasterizerState = &createRasterizerState;
    table.pfnDestroyRasterizerState = &destroyRasterizerState;
    table.pfnCalcPrivateShaderSize = &shaderSize;
    table.pfnCreateVertexShader = &createVertexShader;
    table.pfnCreatePixelShader = &createFragmentShader;
    table.pfnCreateGeometryShader = &createGeometryShader;
    table.pfnCreateComputeShader = &createComputeShader;
    table.pfnCalcPrivateGeometryShaderWithStreamOutput = &streamOutputShaderSize;
    table.pfnCreateGeometryShaderWithStreamOutput = &createStreamOutputShader;
    table.pfnCalcPrivateTessellationShaderSize = &shaderSize;
    table.pfnCreateHullShader = &createHullShader;
    table.pfnCreateDomainShader = &createDomainShader;
    table.pfnDestroyShader = &destroyShader;
    table.pfnCalcPrivateCommandQueueSize = &queueSize0050;
    table.pfnCreateCommandQueue = &createQueue0050;
    table.pfnDestroyCommandQueue = &destroyQueue;
    table.pfnCalcPrivateCommandPoolSize = &poolSize;
    table.pfnCreateCommandPool = &createPool;
    table.pfnDestroyCommandPool = &destroyPool;
    table.pfnResetCommandPool = &resetPool;
    table.pfnCalcPrivatePipelineStateSize = &pipelineSize;
    table.pfnCreatePipelineState = &createPipeline;
    table.pfnDestroyPipelineState = &destroyPipeline;
    table.pfnCalcPrivateCommandListSize = &commandListSize;
    table.pfnCreateCommandList = &createCommandList;
    table.pfnDestroyCommandList = &destroyCommandList;
    table.pfnCalcPrivateFenceSize = &fenceSize;
    table.pfnCreateFence = &createFence;
    table.pfnDestroyFence = &destroyFence;
    table.pfnCalcPrivateDescriptorHeapSize = &descriptorHeapSize;
    table.pfnCreateDescriptorHeap = &createDescriptorHeap;
    table.pfnDestroyDescriptorHeap = &destroyDescriptorHeap;
    table.pfnGetDescriptorSizeInBytes = &descriptorSize;
    table.pfnGetCPUDescriptorHandleForHeapStart = &cpuDescriptorStart;
    table.pfnGetGPUDescriptorHandleForHeapStart = &gpuDescriptorStart;
    table.pfnCreateShaderResourceView = &createSRV;
    table.pfnCreateConstantBufferView = &createCBV;
    table.pfnCreateSampler = &createSampler;
    table.pfnCreateUnorderedAccessView = &createUAV;
    table.pfnCreateRenderTargetView = &createRTV;
    table.pfnCreateDepthStencilView = &createDSV;
    table.pfnCalcPrivateRootSignatureSize = &rootSignatureSize;
    table.pfnCreateRootSignature = &createRootSignature;
    table.pfnDestroyRootSignature = &destroyRootSignature;
    table.pfnMapHeap = &mapHeap;
    table.pfnUnmapHeap = &unmapHeap;
    table.pfnCalcPrivateHeapAndResourceSizes = &resourceSizes;
    table.pfnCreateHeapAndResource = &createHeapAndResource;
    table.pfnDestroyHeapAndResource = &destroyHeapAndResource;
    table.pfnMakeResident = &makeResident;
    table.pfnEvict = &evict;
    table.pfnCalcPrivateOpenedHeapAndResourceSizes = &openedSizes;
    table.pfnOpenHeapAndResource = &openHeapAndResource;
    table.pfnCopyDescriptors = &copyDescriptors;
    table.pfnCopyDescriptorsSimple = &copyDescriptorsSimple;
    table.pfnCalcPrivateQueryHeapSize = &queryHeapSize;
    table.pfnCreateQueryHeap = &createQueryHeap;
    table.pfnDestroyQueryHeap = &destroyQueryHeap;
    table.pfnCalcPrivateCommandSignatureSize = &commandSignatureSize;
    table.pfnCreateCommandSignature = &createCommandSignature;
    table.pfnDestroyCommandSignature = &destroyCommandSignature;
    table.pfnCheckResourceVirtualAddress = &resourceAddress;
    table.pfnCheckResourceAllocationInfo = &resourceAllocationInfo;
    table.pfnCheckSubresourceInfo = &subresourceInfo;
    table.pfnCheckExistingResourceAllocationInfo = &existingResourceAllocationInfo;
    table.pfnOfferResources = &offerResources;
    table.pfnReclaimResources = &reclaimResources;
    table.pfnGetImplicitPhysicalAdapterMask = &implicitAdapterMask;
    table.pfnGetPresentPrivateDriverDataSize = &presentPrivateSize;
    table.pfnQueryNodeMap = &queryNodeMap;
    table.pfnRetrieveShaderComment = &retrieveShaderComment;
    table.pfnCheckResourceAllocationHandle = &resourceAllocationHandle;
    table.pfnCalcPrivatePipelineLibrarySize = &pipelineLibrarySize;
    table.pfnCreatePipelineLibrary = &createPipelineLibrary;
    table.pfnDestroyPipelineLibrary = &destroyPipelineLibrary;
    table.pfnAddPipelineStateToLibrary = &addPipelineToLibrary;
    table.pfnCalcSerializedLibrarySize = &serializedLibrarySize;
    table.pfnSerializeLibrary = &serializeLibrary;
    table.pfnGetDebugAllocationInfo = &debugAllocationInfo;
    table.pfnCalcPrivateCommandRecorderSize = &recorderSize;
    table.pfnCreateCommandRecorder = &createRecorder;
    table.pfnDestroyCommandRecorder = &destroyRecorder;
    table.pfnCommandRecorderSetCommandPoolAsTarget = &setRecorderPool;
    setUnavailable(table.pfnCalcPrivateSchedulingGroupSize);
    setUnavailable(table.pfnCreateSchedulingGroup);
    setUnavailable(table.pfnDestroySchedulingGroup);
    table.pfnEnumerateMetaCommands = &enumerateMetaCommands;
    table.pfnEnumerateMetaCommandParameters = &enumerateMetaCommandParameters;
    table.pfnCalcPrivateMetaCommandSize = &metaCommandSize;
    table.pfnCreateMetaCommand = &createMetaCommand;
    table.pfnDestroyMetaCommand = &destroyMetaCommand;
    table.pfnGetMetaCommandRequiredParameterInfo = &metaCommandRequiredInfo;
    table.pfnCalcPrivateStateObjectSize = &stateObjectSize;
    table.pfnCreateStateObject = &createStateObject;
    table.pfnDestroyStateObject = &destroyStateObject;
    table.pfnGetRaytracingAccelerationStructurePrebuildInfo = &raytracingPrebuildInfo;
    table.pfnCheckDriverMatchingIdentifier = &checkDriverMatchingIdentifier;
    table.pfnGetShaderIdentifier = &getShaderIdentifier;
    table.pfnGetShaderStackSize = &getShaderStackSize;
    table.pfnGetPipelineStackSize = &getPipelineStackSize;
    table.pfnSetPipelineStackSize = &setPipelineStackSize;
    setUnavailable(table.pfnSetBackgroundProcessingMode);
    table.pfnCalcPrivateAddToStateObjectSize = &addToStateObjectSize;
    table.pfnAddToStateObject = &addToStateObject;
    table.pfnCreateSamplerFeedbackUnorderedAccessView = &createSamplerFeedbackUAV;
    table.pfnCreateAmplificationShader = &createAmplificationShader;
    table.pfnCreateMeshShader = &createMeshShader;
    table.pfnCalcPrivateMeshShaderSize = &shaderSize;
    setUnavailable(table.pfnImplicitShaderCacheControl);
    return table;
}

D3D12DDI_DEVICE_FUNCS_CORE_0095 deviceTable95()
{
    const auto old=deviceTable();
    D3D12DDI_DEVICE_FUNCS_CORE_0095 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0095,pfnCalcPrivateDepthStencilStateSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0088,pfnCalcPrivateDepthStencilStateSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0095,pfnCreateDepthStencilState)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0088,pfnCreateDepthStencilState));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateDepthStencilStateSize=&depthStateSize95;
    table.pfnCreateDepthStencilState=&createDepthState95;
    return table;
}

D3D12DDI_DEVICE_FUNCS_CORE_0096 deviceTable96()
{
    const auto old=deviceTable95();
    D3D12DDI_DEVICE_FUNCS_CORE_0096 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0096,pfnCreateSampler)==offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0095,pfnCreateSampler));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCreateSampler=&createSampler96;
    return table;
}

D3D12DDI_DEVICE_FUNCS_CORE_0099 deviceTable99()
{
    const auto old=deviceTable96();
    D3D12DDI_DEVICE_FUNCS_CORE_0099 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0099,pfnCalcPrivateRasterizerStateSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0096,pfnCalcPrivateRasterizerStateSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0099,pfnCreateRasterizerState)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0096,pfnCreateRasterizerState));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0099,pfnCalcPrivatePipelineStateSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0096,pfnCalcPrivatePipelineStateSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0099,pfnCreatePipelineState)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0096,pfnCreatePipelineState));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateRasterizerStateSize=&rasterizerStateSize99;
    table.pfnCreateRasterizerState=&createRasterizerState99;
    table.pfnCalcPrivatePipelineStateSize=&pipelineSize99;
    table.pfnCreatePipelineState=&createPipeline99;
    return table;
}

D3D12DDI_DEVICE_FUNCS_CORE_0100 deviceTable100()
{
    const auto old=deviceTable99();
    D3D12DDI_DEVICE_FUNCS_CORE_0100 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0100,pfnCalcPrivateRootSignatureSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0099,pfnCalcPrivateRootSignatureSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0100,pfnCreateRootSignature)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0099,pfnCreateRootSignature));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateRootSignatureSize=&rootSignatureSize100;
    table.pfnCreateRootSignature=&createRootSignature100;
    return table;
}

D3D12DDI_DEVICE_FUNCS_CORE_0102 deviceTable102()
{
    const auto old=deviceTable100();
    D3D12DDI_DEVICE_FUNCS_CORE_0102 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0102,pfnCalcPrivateRasterizerStateSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0100,pfnCalcPrivateRasterizerStateSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0102,pfnCreateRasterizerState)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0100,pfnCreateRasterizerState));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateRasterizerStateSize=&rasterizerStateSize102;
    table.pfnCreateRasterizerState=&createRasterizerState102;
    return table;
}

D3D12DDI_DEVICE_FUNCS_CORE_0108 deviceTable108()
{
    const auto old=deviceTable102();
    D3D12DDI_DEVICE_FUNCS_CORE_0108 table{};
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0108,pfnGetProgramIdentifier)==sizeof(old));
    static_assert(sizeof(table)==sizeof(old)+2*sizeof(void*));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnGetProgramIdentifier=&getProgramIdentifier;
    table.pfnGetWorkGraphMemoryRequirements=&getWorkGraphMemoryRequirements;
    return table;
}
D3D12DDI_DEVICE_FUNCS_CORE_0109 deviceTable109()
{
    const auto old=deviceTable108();
    D3D12DDI_DEVICE_FUNCS_CORE_0109 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0109,pfnCalcPrivateHeapAndResourceSizes)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0108,pfnCalcPrivateHeapAndResourceSizes));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0109,pfnCreateHeapAndResource)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0108,pfnCreateHeapAndResource));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0109,pfnCheckResourceAllocationInfo)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0108,pfnCheckResourceAllocationInfo));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateHeapAndResourceSizes=&resourceSizes109;
    table.pfnCreateHeapAndResource=&createHeapAndResource109;
    table.pfnCheckResourceAllocationInfo=&resourceAllocationInfo109;
    return table;
}
#if defined(D3D12DDI_BUILD_VERSION_0111)
D3D12DDI_DEVICE_FUNCS_CORE_0111 deviceTable111()
{
    const auto old=deviceTable109();
    D3D12DDI_DEVICE_FUNCS_CORE_0111 table{};
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0111,pfnGetTextureLayouts)==sizeof(old));
    static_assert(sizeof(table)==sizeof(old)+sizeof(void*));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0111,pfnCalcPrivateHeapAndResourceSizes)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0109,pfnCalcPrivateHeapAndResourceSizes));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0111,pfnCreateHeapAndResource)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0109,pfnCreateHeapAndResource));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0111,pfnCheckResourceAllocationInfo)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0109,pfnCheckResourceAllocationInfo));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateHeapAndResourceSizes=&resourceSizes111;
    table.pfnCreateHeapAndResource=&createHeapAndResource111;
    table.pfnCheckResourceAllocationInfo=&resourceAllocationInfo111;
    table.pfnGetTextureLayouts=&textureLayouts111;
    return table;
}
#endif
#if defined(D3D12DDI_BUILD_VERSION_0118)
D3D12DDI_DEVICE_FUNCS_CORE_0112 deviceTable112()
{
    const auto old=deviceTable111();
    D3D12DDI_DEVICE_FUNCS_CORE_0112 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0112,pfnCalcPrivateFenceSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0111,pfnCalcPrivateFenceSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0112,pfnCreateFence)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0111,pfnCreateFence));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateFenceSize=&fenceSize112;
    table.pfnCreateFence=&createFence112;
    return table;
}
UINT APIENTRY applicationStateSize(D3D12DDI_HDEVICE)
{return 0;}
HRESULT APIENTRY applicationState(D3D12DDI_HDEVICE,void *,UINT)
{return E_NOTIMPL;}
D3D12DDI_APPLICATION_SPECIFIC_DRIVER_BLOB_STATUS APIENTRY applicationStateStatus(D3D12DDI_HDEVICE)
{return D3D12DDI_APPLICATION_SPECIFIC_DRIVER_BLOB_NOT_SPECIFIED;}

D3D12DDI_DEVICE_FUNCS_CORE_0113 deviceTable113()
{
    const auto old=deviceTable112();
    D3D12DDI_DEVICE_FUNCS_CORE_0113 table{};
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0113,pfnGetApplicationSpecificDriverState)==sizeof(old));
    static_assert(sizeof(table)==sizeof(old)+3*sizeof(void*));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnGetApplicationSpecificDriverState=&applicationState;
    table.pfnGetApplicationSpecificDriverBlobStatus=&applicationStateStatus;
    table.pfnGetApplicationSpecificDriverStateBlobSize=&applicationStateSize;
    return table;
}
D3D12DDI_DEVICE_FUNCS_CORE_0116 deviceTable116()
{
    const auto old=deviceTable113();
    D3D12DDI_DEVICE_FUNCS_CORE_0116 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0116,pfnCalcPrivateFenceSize)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0113,pfnCalcPrivateFenceSize));
    static_assert(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0116,pfnCreateFence)==
        offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0113,pfnCreateFence));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnCalcPrivateFenceSize=&fenceSize116;
    table.pfnCreateFence=&createFence116;
    return table;
}
#endif
D3D12DDI_COMMAND_LIST_FUNCS_3D_0088 commandListTable()
{
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0088 table{};
    table.pfnCloseCommandList = &closeCommandList;
    table.pfnResetCommandList = &resetCommandList;
    table.pfnDrawInstanced = &draw;
    table.pfnDrawIndexedInstanced = &drawIndexed;
    table.pfnDispatch = &dispatch;
    table.pfnClearUnorderedAccessViewUint = &clearUAVUint;
    table.pfnClearUnorderedAccessViewFloat = &clearUAVFloat;
    table.pfnClearRenderTargetView = &clearRTV;
    table.pfnClearDepthStencilView = &clearDSV;
    table.pfnDiscardResource = &discardResource;
    table.pfnCopyTextureRegion = &copyTexture;
    table.pfnResourceCopy = &copyResource;
    table.pfnCopyTiles = &copyTiles;
    table.pfnCopyBufferRegion = &copyBuffer;
    table.pfnResourceResolveSubresource = &resolveTexture;
    table.pfnExecuteBundle = &executeBundle;
    table.pfnExecuteIndirect = &executeIndirect;
    table.pfnResourceBarrier = &resourceBarriers;
    table.pfnBlt = &blt;
    table.pfnPresent = &present;
    table.pfnBeginQuery = &beginQuery;
    table.pfnEndQuery = &endQuery;
    table.pfnResolveQueryData = &resolveQuery;
    table.pfnSetPredication = &setPredication;
    table.pfnIaSetTopology = &setTopology;
    table.pfnRsSetViewports = &setViewports;
    table.pfnRsSetScissorRects = &setScissors;
    table.pfnOmSetBlendFactor = &setBlendFactor;
    table.pfnOmSetStencilRef = &setStencilRef;
    table.pfnSetPipelineState = &setPipeline;
    table.pfnSetDescriptorHeaps = &setDescriptorHeaps;
    table.pfnSetComputeRootSignature = &setComputeRoot;
    table.pfnSetGraphicsRootSignature = &setGraphicsRoot;
    table.pfnSetComputeRootDescriptorTable = &setComputeTable;
    table.pfnSetGraphicsRootDescriptorTable = &setGraphicsTable;
    table.pfnSetComputeRoot32BitConstant = &setComputeConstant;
    table.pfnSetGraphicsRoot32BitConstant = &setGraphicsConstant;
    table.pfnSetComputeRoot32BitConstants = &setComputeConstants;
    table.pfnSetGraphicsRoot32BitConstants = &setGraphicsConstants;
    table.pfnSetComputeRootConstantBufferView = &setComputeCBV;
    table.pfnSetGraphicsRootConstantBufferView = &setGraphicsCBV;
    table.pfnSetComputeRootShaderResourceView = &setComputeSRV;
    table.pfnSetGraphicsRootShaderResourceView = &setGraphicsSRV;
    table.pfnSetComputeRootUnorderedAccessView = &setComputeUAV;
    table.pfnSetGraphicsRootUnorderedAccessView = &setGraphicsUAV;
    table.pfnIASetIndexBuffer = &setIndexBuffer;
    table.pfnIASetVertexBuffers = &setVertexBuffers;
    table.pfnSOSetTargets = &setStreamOutputTargets;
    table.pfnOMSetRenderTargets = &setRenderTargets;
    table.pfnSetMarker = &setMarker;
    table.pfnClearRootArguments = &clearRootArguments;
    table.pfnAtomicCopyBufferRegion=&atomicCopyBuffer;
    table.pfnOMSetDepthBounds = &setDepthBounds;
    table.pfnSetSamplePositions = &setSamplePositions;
    table.pfnResourceResolveSubresourceRegion = &resolveRegion;
    setUnavailable(table.pfnSetProtectedResourceSession);
    table.pfnWriteBufferImmediate = &writeBufferImmediate;
    table.pfnSetViewInstanceMask=&setViewInstanceMask;
    table.pfnInitializeMetaCommand = &initializeMetaCommand;
    table.pfnExecuteMetaCommand = &executeMetaCommand;
    table.pfnBuildRaytracingAccelerationStructure = &buildRaytracingAccelerationStructure;
    table.pfnEmitRaytracingAccelerationStructurePostbuildInfo = &emitRaytracingAccelerationStructurePostbuildInfo;
    table.pfnCopyRaytracingAccelerationStructure = &copyRaytracingAccelerationStructure;
    table.pfnSetPipelineState1 = &setPipelineState1;
    table.pfnDispatchRays = &dispatchRays;
    setUnavailable(table.pfnRSSetShadingRate);
    setUnavailable(table.pfnRSSetShadingRateImage);
    table.pfnDispatchMesh = &dispatchMesh;
    table.pfnBarrier = &enhancedBarriers;
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_3D_0094 commandListTable94()
{
    const auto old=commandListTable();D3D12DDI_COMMAND_LIST_FUNCS_3D_0094 table{};
    // WDK 0094 keeps the 0088 prefix through DispatchMesh, changes the
    // barrier callback signature, and appends the optional 0092 alpha factor.
    static_assert(offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0094,pfnBarrier)==
        offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0088,pfnBarrier));
    static_assert(sizeof(table)==sizeof(old)+sizeof(void*));
    std::memcpy(&table,&old,offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0094,pfnBarrier));
    table.pfnBarrier=&enhancedBarriers94;
    setUnavailable(table.pfnOmSetAlphaBlendFactor); // WDK marks this slot unused in 0094
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_3D_0095 commandListTable95()
{
    const auto old=commandListTable94();
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0095 table{};
    static_assert(offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0095,pfnOmSetFrontAndBackStencilRef)==sizeof(old));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnOmSetFrontAndBackStencilRef=&setStencilRefs;
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_3D_0099 commandListTable99()
{
    const auto old=commandListTable95();
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0099 table{};
    static_assert(offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0099,pfnRSSetDepthBias)==sizeof(old));
    static_assert(sizeof(table)==sizeof(old)+2*sizeof(void*));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnRSSetDepthBias=&setDepthBias;
    table.pfnIASetIndexBufferStripCutValue=&setIndexStripCut;
    return table;
}

D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 commandListTable108()
{
    const auto old=commandListTable99();
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 table{};
    static_assert(offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108,pfnSetProgram)==sizeof(old));
    static_assert(sizeof(table)==sizeof(old)+2*sizeof(void*));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnSetProgram=&setWorkGraphProgram;
    table.pfnDispatchGraph=&dispatchGraph;
    return table;
}
#if defined(D3D12DDI_BUILD_VERSION_0118)
template<class T> T bypassArgument(T value)
{return value;}
D3D12DDI_HPIPELINESTATE bypassArgument(D3D12DDI_API_HPIPELINESTATE handle)
{return handle.pDrvPrivate?GetDriverPipelineStateHandle(handle):D3D12DDI_HPIPELINESTATE{};}
D3D12DDI_HROOTSIGNATURE bypassArgument(D3D12DDI_API_HROOTSIGNATURE handle)
{return GetDriverRootSignatureHandle(handle);}
D3D12DDI_HSTATEOBJECT_0054 bypassArgument(D3D12DDI_API_HSTATEOBJECT handle)
{return handle.pDrvPrivate?GetDriverStateObjectHandle(handle):D3D12DDI_HSTATEOBJECT_0054{};}

template<class Signature,auto Operation> struct RuntimeBypass;
template<auto Operation,class... Args>
struct RuntimeBypass<void (APIENTRY *)(D3D12DDI_API_HCOMMANDLIST,Args...),Operation> {
    static void APIENTRY call(D3D12DDI_API_HCOMMANDLIST handle,Args... args)
    {
        if(handle.pDrvPrivate)
            Operation(GetDriverCommandListHandle(handle),bypassArgument(args)...);
    }
};
D3D12DDI_COMMAND_LIST_FUNCS_3D_0114 commandListTable114()
{
    const auto old=commandListTable108();
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0114 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0114,pfnDrawInstanced)==
        offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108,pfnDrawInstanced));
    static_assert(offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0114,pfnDispatchGraph)==
        offsetof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108,pfnDispatchGraph));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnDrawInstanced=&RuntimeBypass<decltype(table.pfnDrawInstanced),&draw>::call;
    table.pfnDrawIndexedInstanced=&RuntimeBypass<decltype(table.pfnDrawIndexedInstanced),&drawIndexed>::call;
    table.pfnDispatch=&RuntimeBypass<decltype(table.pfnDispatch),&dispatch>::call;
    table.pfnIaSetTopology=&RuntimeBypass<decltype(table.pfnIaSetTopology),&setTopology>::call;
    table.pfnRsSetViewports=&RuntimeBypass<decltype(table.pfnRsSetViewports),&setViewports>::call;
    table.pfnRsSetScissorRects=&RuntimeBypass<decltype(table.pfnRsSetScissorRects),&setScissors>::call;
    table.pfnOmSetBlendFactor=&RuntimeBypass<decltype(table.pfnOmSetBlendFactor),&setBlendFactor>::call;
    table.pfnOmSetStencilRef=&RuntimeBypass<decltype(table.pfnOmSetStencilRef),&setStencilRef>::call;
    table.pfnSetPipelineState=&RuntimeBypass<decltype(table.pfnSetPipelineState),&setPipeline>::call;
    table.pfnSetComputeRootSignature=&RuntimeBypass<decltype(table.pfnSetComputeRootSignature),&setComputeRoot>::call;
    table.pfnSetGraphicsRootSignature=&RuntimeBypass<decltype(table.pfnSetGraphicsRootSignature),&setGraphicsRoot>::call;
    table.pfnSetComputeRootDescriptorTable=&RuntimeBypass<decltype(table.pfnSetComputeRootDescriptorTable),&setComputeTable>::call;
    table.pfnSetGraphicsRootDescriptorTable=&RuntimeBypass<decltype(table.pfnSetGraphicsRootDescriptorTable),&setGraphicsTable>::call;
    table.pfnSetComputeRoot32BitConstant=&RuntimeBypass<decltype(table.pfnSetComputeRoot32BitConstant),&setComputeConstant>::call;
    table.pfnSetGraphicsRoot32BitConstant=&RuntimeBypass<decltype(table.pfnSetGraphicsRoot32BitConstant),&setGraphicsConstant>::call;
    table.pfnSetComputeRoot32BitConstants=&RuntimeBypass<decltype(table.pfnSetComputeRoot32BitConstants),&setComputeConstants>::call;
    table.pfnSetGraphicsRoot32BitConstants=&RuntimeBypass<decltype(table.pfnSetGraphicsRoot32BitConstants),&setGraphicsConstants>::call;
    table.pfnSetComputeRootConstantBufferView=&RuntimeBypass<decltype(table.pfnSetComputeRootConstantBufferView),&setComputeCBV>::call;
    table.pfnSetGraphicsRootConstantBufferView=&RuntimeBypass<decltype(table.pfnSetGraphicsRootConstantBufferView),&setGraphicsCBV>::call;
    table.pfnSetComputeRootShaderResourceView=&RuntimeBypass<decltype(table.pfnSetComputeRootShaderResourceView),&setComputeSRV>::call;
    table.pfnSetGraphicsRootShaderResourceView=&RuntimeBypass<decltype(table.pfnSetGraphicsRootShaderResourceView),&setGraphicsSRV>::call;
    table.pfnSetComputeRootUnorderedAccessView=&RuntimeBypass<decltype(table.pfnSetComputeRootUnorderedAccessView),&setComputeUAV>::call;
    table.pfnSetGraphicsRootUnorderedAccessView=&RuntimeBypass<decltype(table.pfnSetGraphicsRootUnorderedAccessView),&setGraphicsUAV>::call;
    table.pfnIASetIndexBuffer=&RuntimeBypass<decltype(table.pfnIASetIndexBuffer),&setIndexBuffer>::call;
    table.pfnIASetVertexBuffers=&RuntimeBypass<decltype(table.pfnIASetVertexBuffers),&setVertexBuffers>::call;
    table.pfnSOSetTargets=&RuntimeBypass<decltype(table.pfnSOSetTargets),&setStreamOutputTargets>::call;
    table.pfnOMSetRenderTargets=&RuntimeBypass<decltype(table.pfnOMSetRenderTargets),&setRenderTargets>::call;
    table.pfnOMSetDepthBounds=&RuntimeBypass<decltype(table.pfnOMSetDepthBounds),&setDepthBounds>::call;
    table.pfnSetSamplePositions=&RuntimeBypass<decltype(table.pfnSetSamplePositions),&setSamplePositions>::call;
    table.pfnSetViewInstanceMask=&RuntimeBypass<decltype(table.pfnSetViewInstanceMask),&setViewInstanceMask>::call;
    table.pfnSetPipelineState1=&RuntimeBypass<decltype(table.pfnSetPipelineState1),&setPipelineState1>::call;
    table.pfnDispatchRays=&RuntimeBypass<decltype(table.pfnDispatchRays),&dispatchRays>::call;
    table.pfnRSSetShadingRate=nullptr;
    setUnavailable(table.pfnRSSetShadingRate);
    table.pfnDispatchMesh=&RuntimeBypass<decltype(table.pfnDispatchMesh),&dispatchMesh>::call;
    table.pfnOmSetFrontAndBackStencilRef=&RuntimeBypass<decltype(table.pfnOmSetFrontAndBackStencilRef),&setStencilRefs>::call;
    table.pfnRSSetDepthBias=&RuntimeBypass<decltype(table.pfnRSSetDepthBias),&setDepthBias>::call;
    table.pfnIASetIndexBufferStripCutValue=&RuntimeBypass<decltype(table.pfnIASetIndexBufferStripCutValue),&setIndexStripCut>::call;
    table.pfnSetProgram=&RuntimeBypass<decltype(table.pfnSetProgram),&setWorkGraphProgram>::call;
    table.pfnDispatchGraph=&RuntimeBypass<decltype(table.pfnDispatchGraph),&dispatchGraph>::call;
    return table;
}
#endif
D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 queueTable()
{
    D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 table{};
    table.pfnExecuteCommandLists = &executeLists;
    setUnavailable(table.pfnUnused);
    setUnavailable(table.pfnUnused2);
    table.pfnUpdateTileMappings = &updateTileMappings;
    table.pfnCopyTileMappings = &copyTileMappings;
    table.pfnSignalFence = &signalFence;
    table.pfnWaitForFence = &waitFence;
    return table;
}

D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 extendedTable()
{
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 table{};
    table.pfnGetSupportedExtendedFeatures = &extendedFeatures;
    table.pfnGetSupportedExtendedFeatureVersions=&extendedFeatureVersions;
    table.pfnEnableExtendedFeature=&enableExtendedFeature;
    table.pfnSetExtendedFeatureCallbacks=&setExtendedFeatureCallbacks;
    return table;
}

D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 extendedTable96()
{
    const auto old=extendedTable();
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 table{};
    static_assert(sizeof(table)==sizeof(old));
    static_assert(offsetof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0096,pfnGetSupportedExtendedFeatures)==offsetof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021,pfnGetSupportedExtendedFeatures));
    std::memcpy(&table,&old,sizeof(old));
    table.pfnGetSupportedExtendedFeatures=&extendedFeatures96;
    return table;
}

DXGI1_4_DDI_BASE_FUNCTIONS dxgiTable()
{
    DXGI1_4_DDI_BASE_FUNCTIONS table{};
    setUnavailable(table.pfnPresent);
    setUnavailable(table.pfnGetGammaCaps);
    setUnavailable(table.pfnSetDisplayMode);
    table.pfnSetResourcePriority = &dxgiSetResourcePriority;
    table.pfnQueryResourceResidency = &dxgiQueryResidency;
    setUnavailable(table.pfnRotateResourceIdentities);
    setUnavailable(table.pfnBlt);
    setUnavailable(table.pfnResolveSharedResource);
    setUnavailable(table.pfnBlt1);
    table.pfnOfferResources = &dxgiOfferResources;
    table.pfnReclaimResources = &dxgiReclaimResources;
    setUnavailable(table.pfnGetMultiplaneOverlayCaps);
    setUnavailable(table.pfnGetMultiplaneOverlayGroupCaps);
    setUnavailable(table.pfnPresentMultiplaneOverlay);
    setUnavailable(table.pfnPresent1);
    setUnavailable(table.pfnCheckPresentDurationSupport);
    table.pfnTrimResidencySet = &dxgiTrimResidency;
    setUnavailable(table.pfnCheckMultiplaneOverlayColorSpaceSupport);
    setUnavailable(table.pfnPresentMultiplaneOverlay1);
    return table;
}
