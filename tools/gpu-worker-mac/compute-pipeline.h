#pragma once

#include "root-signature.h"
#include "shader-compiler.h"
#include <unordered_map>
#include <array>

namespace asb {

struct ShaderSource {
    ShaderStage stage;
    std::vector<std::uint8_t> bytecode;
    std::vector<std::uint8_t> queryBytecode;
    std::uint32_t queryFlags=0;
    std::array<std::vector<std::uint8_t>,FragmentOmitMask+1> attachmentBytecode{},queryAttachmentBytecode{};
    bool usesAtomic64=false;
};

struct NativeComputePipeline {
    std::shared_ptr<NativeRootSignature> root;
    std::shared_ptr<const ShaderSource> querySource;
    std::shared_ptr<NativeComputePipeline> queryCompanion(const MetalDevice &device);
    id<MTLComputePipelineState> state = nil;
    MTLSize threadsPerGroup{};
    bool usesInlineRaytracing=false,usesAtomic64=false;
    std::shared_ptr<const NativeShader> modernShader;
    id<MTLComputePipelineState> modernStateForDispatch(const MetalDevice &device);
    ~NativeComputePipeline() { [modernState_ release];[state release]; }
private:
    std::mutex queryMutex_;
    std::shared_ptr<NativeComputePipeline> queryPipeline_;
    std::mutex modernMutex_;
    id<MTLComputePipelineState> modernState_=nil;
    bool modernAttempted_=false;
};

template<class T>
class PipelineObjectTable {
public:
    using Object=std::shared_ptr<T>;

    const Object &lookup(std::uint64_t id) const {
        const auto &bucket=buckets_[bucketIndex(id)];
        if(bucket){
            const auto found=bucket->find(id);
            if(found!=bucket->end())return found->second;
        }
        static const Object absent;
        return absent;
    }
    void emplace(std::uint64_t id,Object object) {
        auto &bucket=buckets_[bucketIndex(id)];
        if(!bucket)bucket=std::make_shared<Bucket>();
        else if(bucket.use_count()!=1)bucket=std::make_shared<Bucket>(*bucket);
        bucket->emplace(id,std::move(object));
    }
    std::size_t erase(std::uint64_t id) {
        auto &bucket=buckets_[bucketIndex(id)];
        if(!bucket||!bucket->count(id))return 0;
        if(bucket->size()==1){bucket.reset();return 1;}
        if(bucket.use_count()!=1)bucket=std::make_shared<Bucket>(*bucket);
        return bucket->erase(id);
    }
    bool empty() const {
        for(const auto &bucket:buckets_)if(bucket&&!bucket->empty())return false;
        return true;
    }
    void clear() {buckets_={};}
    template<class F> void forEach(F &&visit) const {
        for(const auto &bucket:buckets_)if(bucket)
            for(const auto &entry:*bucket)visit(entry.second);
    }
private:
    using Bucket=std::unordered_map<std::uint64_t,Object>;
    static constexpr std::size_t bucketCount=64;
    static std::size_t bucketIndex(std::uint64_t id) {
        return std::hash<std::uint64_t>{}(id)%bucketCount;
    }
    std::array<std::shared_ptr<Bucket>,bucketCount> buckets_{};
};

using RootTable = PipelineObjectTable<NativeRootSignature>;
using ComputePipelineTable = PipelineObjectTable<NativeComputePipeline>;

std::shared_ptr<NativeComputePipeline> createComputePipeline(const MetalDevice &device,
    std::shared_ptr<const ShaderSource> source,std::shared_ptr<NativeRootSignature> root,std::uint32_t &error);

} // namespace asb
