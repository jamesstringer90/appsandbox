#pragma once
#include "submission.h"
#define BOOL ASBWindowsBOOL
#include "../transport/command-stream.h"
#undef BOOL

namespace asb {
class IndirectOperations;
class ResolvePipelines;
using TextureBlitEncoder=std::function<id<MTL4ComputeCommandEncoder>(id<MTLTexture>,id<MTLTexture>)>;
class NativeBlitBatch {
public:
    NativeBlitBatch(id<MTLCommandBuffer> &submission,id<MTLFence> fence)
        :submission_(submission),fence_(fence){}
    ~NativeBlitBatch(){finish();}
    NativeBlitBatch(const NativeBlitBatch &)=delete;
    NativeBlitBatch &operator=(const NativeBlitBatch &)=delete;
    id<MTLBlitCommandEncoder> acquire(bool wait);
    bool finish();
private:
    id<MTLCommandBuffer> &submission_;
    id<MTLFence> fence_;
    id<MTLBlitCommandEncoder> encoder_=nil;
    bool waited_=false;
};
SubmissionStatus encodeTextureRegion(id<MTLCommandBuffer> submission,
    const CopyTextureCommand &command, const BufferTable &buffers, const TextureTable &textures,
    id<MTLFence> fence, bool wait, IndirectOperations *indirect = nullptr, id<MTLBuffer> predicate = nil,
    NativeBlitBatch *batch = nullptr, ResolvePipelines *resolver = nullptr,
    NativeTransientStorage *storage = nullptr, NativeUtilityEncoding *utility = nullptr, const TextureBlitEncoder *native = nullptr);
SubmissionStatus encodeMipGeneration(id<MTLCommandBuffer>,const MetalDevice &,id<MTLTexture>,std::uint32_t,
    id<MTLFence>,bool,IndirectOperations &,id<MTLBuffer>,NativeMemoryLeases &);
bool encodeMappedTexture(id<MTLCommandBuffer>,const MappedTexture &,bool upload,id<MTLFence>,bool wait);
bool encodeTextureViewSync(id<MTLCommandBuffer>,const TextureViewBacking &,bool toOrdinary,id<MTLFence>,bool wait);
SubmissionStatus encodeWholeTextureCopy(id<MTLCommandBuffer> submission,
    id<MTLTexture> source, id<MTLTexture> destination, id<MTLFence> fence, bool wait,
    id<MTL4ComputeCommandEncoder> modern=nil);
SubmissionStatus encodeSparseTileCopy(id<MTLCommandBuffer>,const CopyTilesCommand &,const SparseTileLayout &,
    const BufferTable &,const TextureTable &,id<MTLFence>,bool,IndirectOperations *,id<MTLBuffer>,NativeTransientStorage &);
SubmissionStatus encodeMultisampleResolve(id<MTLCommandBuffer> submission,
    const ResolveRegionCommand &command, const BufferTable &buffers,const TextureTable &textures, id<MTLFence> fence, bool wait,
    ResolvePipelines *resolver, IndirectOperations *indirect, id<MTLBuffer> predicate, bool &encoded,
    NativeTransientStorage &,NativeUtilityEncoding &);
} // namespace asb
