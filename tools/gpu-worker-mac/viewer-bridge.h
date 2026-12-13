#pragma once
#include <Metal/Metal.h>
#include <cstdint>
#include <functional>
#include <memory>

namespace asb {
class ViewerBridge {
public:
    using ProcessIdentity=std::function<std::uint64_t(std::uint32_t)>;
    ViewerBridge();
    ~ViewerBridge();
    bool open(const char *surfacePath,bool secondary);
    void setProcessIdentity(ProcessIdentity identity);
    int pollFd() const noexcept;
    short pollEvents() const noexcept;
    bool pending() const noexcept;
    void service();
    void publish();
    bool capture(std::uint32_t pid,std::uint64_t processKey,id<MTLCommandBuffer> submission,
        id<MTLTexture> source,id<MTLFence> orderingFence);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
