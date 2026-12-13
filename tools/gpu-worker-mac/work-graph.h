#pragma once
#include "submission.h"

namespace asb {
struct WorkGraphSetProgramCommand;
struct WorkGraphDispatchCommand;
bool configureNativeWorkGraphBacking(NativeWorkGraphProgram &);
SubmissionStatus encodeNativeWorkGraph(id<MTLComputeCommandEncoder>,id<MTLDevice>,NativeTransientStorage &,
    std::vector<id<MTLIndirectCommandBuffer>> &,const NativeWorkGraphProgram &,const WorkGraphSetProgramCommand &,
    const WorkGraphDispatchCommand &,const std::byte *,std::size_t,BufferAddressIndex &);
}
