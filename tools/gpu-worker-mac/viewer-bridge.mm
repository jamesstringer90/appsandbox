#include "viewer-bridge.h"
#include "texture-resources.h"
#include "asb_gpu_display.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstddef>
#include <new>
#include <mutex>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace asb {
namespace {
enum SlotState : unsigned { Free, Writing, Ready, Owned, Failed };
struct Slot {
    id<MTLTexture> texture=nil;
    std::atomic<unsigned> state{Free};
    std::uint64_t sequence=0;
    ~Slot(){[texture release];}
};
struct Generation {
    std::array<Slot,ASB_DIRECT_SLOTS> slots;
    std::string path;
    std::uint64_t id=0,bytes=0;
    std::uint32_t width=0,height=0,format=0,pitch=0;
    bool occupied() const {
        return std::any_of(slots.begin(),slots.end(),[](const Slot &s){return s.state.load(std::memory_order_acquire)!=Free;});
    }
    ~Generation(){if(!path.empty())unlink(path.c_str());}
};
struct Capture {
    std::shared_ptr<Generation> generation;
    unsigned slot;
    std::atomic<bool> finished{false};
    Capture(std::shared_ptr<Generation> g,unsigned s):generation(std::move(g)),slot(s){}
    void finish(bool ok) {
        if(!finished.exchange(true,std::memory_order_acq_rel))
            generation->slots[slot].state.store(ok?Ready:Failed,std::memory_order_release);
    }
    ~Capture(){finish(false);}
};
}
struct ViewerBridge::Impl {
    mutable std::mutex lock;
    int listener=-1,connection=-1;
    std::string directory,socketPath;
    ProcessIdentity identity;
    std::uint32_t pid=0;
    std::uint64_t key=0,generation=0,sequence=0,lastPublished=0;
    bool greeted=false,sourceEvents=false;
    AsbDirectFrame input{};
    std::size_t inputBytes=0,outputBytes=0;
    std::deque<AsbDirectFrame> outgoing;
    std::shared_ptr<Generation> active;
    std::deque<std::shared_ptr<Generation>> retired;
    AsbDirectFrame lastFrame{},bootstrap{};
    std::uint64_t lastKey=0;
    std::shared_ptr<Generation> lastGeneration,bootstrapGeneration;
    bool lastFrameIntact()const{
        if(!lastGeneration||lastFrame.slot>=ASB_DIRECT_SLOTS)return false;
        const auto &slot=lastGeneration->slots[lastFrame.slot];
        const auto state=slot.state.load(std::memory_order_acquire);
        return slot.sequence==lastFrame.sequence&&(state==Free||state==Owned);
    }
    void clearLast(){lastGeneration.reset();lastFrame={};lastKey=0;}
    ~Impl(){disconnect();if(listener>=0){close(listener);unlink(socketPath.c_str());}}
    void disconnect(){
        if(connection>=0)close(connection);
        connection=-1;pid=0;key=0;greeted=sourceEvents=false;
        inputBytes=outputBytes=0;outgoing.clear();
        if(!lastFrameIntact())clearLast();
        active.reset();retired.clear();bootstrapGeneration.reset();bootstrap={};lastPublished=0;
    }
    bool checkSource(){
        if(!pid)return false;
        if(identity&&identity(pid)==key&&key)return true;
        if(!sourceEvents){disconnect();return false;}
        AsbDirectFrame lost{};lost.magic=ASB_DIRECT_DISPLAY_MAGIC;
        lost.type=ASB_DIRECT_SOURCE_LOST;lost.sourcePid=pid;lost.generation=generation;
        if(outputBytes){disconnect();return false;}
        outgoing.clear();outgoing.push_back(lost);
        pid=0;key=0;clearLast();return false;
    }
    void reclaim(){
        for(auto &g:retired)for(auto &s:g->slots){
            auto state=s.state.load(std::memory_order_acquire);
            if(state==Ready||state==Failed)s.state.store(Free,std::memory_order_release);
        }
        retired.erase(std::remove_if(retired.begin(),retired.end(),[](const auto &g){return !g->occupied();}),retired.end());
    }
    bool configure(id<MTLDevice> device,std::uint32_t w,std::uint32_t h,std::uint32_t format){
        if(active&&active->width==w&&active->height==h&&active->format==format&&active->slots[0].texture.device==device)return true;
        if(!w||!h||w>8192||h>8192||generation==UINT64_MAX)return false;
        reclaim();
        if(active&&active->occupied()&&retired.size()>=ASB_DIRECT_SLOTS-1)return false;
        const std::uint32_t texel=asb_direct_format_bytes(format);
        if(!texel)return false;
        const std::uint32_t pitch=(w*texel+255)&~255u;
        const std::uint64_t bytes=(std::uint64_t(pitch)*h+65535)&~UINT64_C(65535);
        const std::uint64_t total=bytes*ASB_DIRECT_SLOTS;
        if(!bytes||total>ASB_DIRECT_MAX_STORAGE_BYTES)return false;
        auto fresh=std::make_shared<Generation>();
        fresh->path=directory+"/gpu-viewer-XXXXXX";
        const int fd=mkstemp(fresh->path.data());
        if(fd<0){fresh->path.clear();return false;}
        void *mapping=MAP_FAILED;
        if(!ftruncate(fd,static_cast<off_t>(total)))mapping=mmap(nullptr,total,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        close(fd);
        if(mapping==MAP_FAILED)return false;
        auto lease=std::shared_ptr<void>(mapping,[total](void *p){munmap(p,total);});
        for(unsigned i=0;i<ASB_DIRECT_SLOTS;++i){
            fresh->slots[i].texture=newSharedSurfaceTexture(device,static_cast<std::byte *>(mapping)+bytes*i,
                bytes,w,h,format,pitch,lease);
            if(!fresh->slots[i].texture)return false;
        }
        fresh->id=++generation;fresh->bytes=bytes;fresh->width=w;fresh->height=h;
        fresh->format=format;fresh->pitch=pitch;
        if(active&&active->occupied())retired.push_back(std::move(active));
        active=std::move(fresh);return true;
    }
    void acknowledge(const AsbDirectFrame &ack){
        auto match=[&](const std::shared_ptr<Generation> &g){
            if(!g||g->id!=ack.generation||ack.slot>=ASB_DIRECT_SLOTS)return;
            auto &s=g->slots[ack.slot];
            if(s.state.load(std::memory_order_acquire)==Owned&&asb_direct_ack_matches(&ack,g->id,s.sequence,2))
                s.state.store(Free,std::memory_order_release);
        };
        if(bootstrapGeneration&&ack.slot==bootstrap.slot&&asb_direct_ack_matches(&ack,bootstrap.generation,bootstrap.sequence,2)){
            bootstrapGeneration.reset();bootstrap={};
        }
        match(active);for(auto &g:retired)match(g);reclaim();
    }
    void service(){
        if(listener<0)return;
        if(connection<0){
            connection=accept(listener,nullptr,nullptr);if(connection<0)return;
            uid_t uid=0;gid_t gid=0;int one=1;
            if(getpeereid(connection,&uid,&gid)||(uid!=getuid()&&uid!=0)||
               setsockopt(connection,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof(one))||
               fcntl(connection,F_SETFL,O_NONBLOCK)){disconnect();return;}
        }
        checkSource();if(connection<0)return;
        for(unsigned n=0;n<16;++n){
            auto got=recv(connection,reinterpret_cast<std::byte *>(&input)+inputBytes,sizeof(input)-inputBytes,0);
            if(got<0&&errno==EINTR){--n;continue;}
            if(got<0&&(errno==EAGAIN||errno==EWOULDBLOCK))break;
            if(got<=0){disconnect();return;}
            inputBytes+=static_cast<std::size_t>(got);if(inputBytes!=sizeof(input))continue;
            inputBytes=0;
            if(input.magic!=ASB_DIRECT_DISPLAY_MAGIC||input.reserved){disconnect();return;}
            if(input.type==ASB_DIRECT_HELLO&&!greeted&&input.sourcePid&&input.sequence<=ASB_DIRECT_SOURCE_EVENTS){
                greeted=true;sourceEvents=input.sequence==ASB_DIRECT_SOURCE_EVENTS;pid=input.sourcePid;
                key=identity?identity(pid):0;
                checkSource();if(connection<0)return;
                if(pid&&lastFrameIntact()&&lastFrame.sourcePid==pid&&lastKey==key){
                    bootstrap=lastFrame;bootstrapGeneration=lastGeneration;
                    outgoing.push_back(bootstrap);lastPublished=bootstrap.sequence;
                }
            }else if(input.type==ASB_DIRECT_ACK&&greeted&&input.slot<ASB_DIRECT_SLOTS){acknowledge(input);}
            else{disconnect();return;}
        }
        while(!outgoing.empty()){
            const auto &m=outgoing.front();
            auto sent=send(connection,reinterpret_cast<const std::byte *>(&m)+outputBytes,sizeof(m)-outputBytes,0);
            if(sent<0&&errno==EINTR)continue;
            if(sent<0&&(errno==EAGAIN||errno==EWOULDBLOCK))break;
            if(sent<=0){disconnect();return;}
            outputBytes+=static_cast<std::size_t>(sent);
            if(outputBytes!=sizeof(m))break;
            outputBytes=0;outgoing.pop_front();
        }
    }
};
ViewerBridge::ViewerBridge():impl_(std::make_unique<Impl>()){}
ViewerBridge::~ViewerBridge()=default;
bool ViewerBridge::open(const char *path,bool secondary){
    auto &s=*impl_;s.directory=path;const auto slash=s.directory.find_last_of('/');
    if(slash==std::string::npos)return false;s.directory.resize(slash);
    s.socketPath=s.directory+"/"+(secondary?"gpu-viewer-test.sock":ASB_GPU_DISPLAY_SOCKET_NAME);
    sockaddr_un address{};address.sun_family=AF_UNIX;
    if(s.socketPath.size()>=sizeof(address.sun_path))return false;
    std::memcpy(address.sun_path,s.socketPath.c_str(),s.socketPath.size()+1);
    struct stat old{};if(!lstat(s.socketPath.c_str(),&old)){
        if(!S_ISSOCK(old.st_mode)||old.st_uid!=getuid()||unlink(s.socketPath.c_str()))return false;
    }
    const int fd=socket(AF_UNIX,SOCK_STREAM,0);if(fd<0)return false;
    if(bind(fd,reinterpret_cast<sockaddr *>(&address),sizeof(address))){close(fd);return false;}
    if(chmod(s.socketPath.c_str(),0600)||listen(fd,1)||fcntl(fd,F_SETFL,O_NONBLOCK)){
        close(fd);unlink(s.socketPath.c_str());return false;
    }
    s.listener=fd;return true;
}
void ViewerBridge::setProcessIdentity(ProcessIdentity identity){std::lock_guard<std::mutex> guard(impl_->lock);impl_->identity=std::move(identity);}
int ViewerBridge::pollFd()const noexcept{std::lock_guard<std::mutex> guard(impl_->lock);return impl_->connection>=0?impl_->connection:impl_->listener;}
short ViewerBridge::pollEvents()const noexcept{std::lock_guard<std::mutex> guard(impl_->lock);return POLLIN|(impl_->connection>=0&&!impl_->outgoing.empty()?POLLOUT:0);}
bool ViewerBridge::pending()const noexcept{
    std::lock_guard<std::mutex> guard(impl_->lock);
    auto writing=[](const auto &g){return g&&std::any_of(g->slots.begin(),g->slots.end(),[](const Slot &s){
        const auto state=s.state.load(std::memory_order_acquire);return state==Writing||state==Ready||state==Failed;});};
    return writing(impl_->active)||std::any_of(impl_->retired.begin(),impl_->retired.end(),writing);
}
void ViewerBridge::service(){std::lock_guard<std::mutex> guard(impl_->lock);impl_->service();}
void ViewerBridge::publish(){
    auto &s=*impl_;std::lock_guard<std::mutex> guard(s.lock);s.reclaim();
    if(!s.checkSource()||!s.active||s.outgoing.size()>=ASB_DIRECT_SLOTS){s.service();return;}
    auto &g=*s.active;unsigned newest=ASB_DIRECT_SLOTS;
    for(unsigned i=0;i<ASB_DIRECT_SLOTS;++i){
        auto &slot=g.slots[i];const auto state=slot.state.load(std::memory_order_acquire);
        if(state==Failed||(state==Ready&&slot.sequence<=s.lastPublished))slot.state.store(Free,std::memory_order_release);
        else if(state==Ready&&(newest==ASB_DIRECT_SLOTS||slot.sequence>g.slots[newest].sequence))newest=i;
    }
    if(newest<ASB_DIRECT_SLOTS){
        for(unsigned i=0;i<ASB_DIRECT_SLOTS;++i)if(i!=newest&&g.slots[i].state.load(std::memory_order_acquire)==Ready)
            g.slots[i].state.store(Free,std::memory_order_release);
        auto &slot=g.slots[newest];AsbDirectFrame frame{};frame.magic=ASB_DIRECT_DISPLAY_MAGIC;
        frame.type=ASB_DIRECT_FRAME;frame.slot=newest;frame.sequence=slot.sequence;frame.generation=g.id;
        frame.width=g.width;frame.height=g.height;frame.format=g.format;frame.rowPitch=g.pitch;frame.sourcePid=s.pid;
        frame.offset=g.bytes*newest;frame.bytes=g.bytes*ASB_DIRECT_SLOTS;
        if(g.path.size()<sizeof(frame.path)){
            std::memcpy(frame.path,g.path.c_str(),g.path.size()+1);s.outgoing.push_back(frame);
            slot.state.store(Owned,std::memory_order_release);s.lastPublished=slot.sequence;
            s.lastFrame=frame;s.lastGeneration=s.active;s.lastKey=s.key;
        }else slot.state.store(Free,std::memory_order_release);
    }
    s.service();
}
bool ViewerBridge::capture(std::uint32_t pid,std::uint64_t processKey,id<MTLCommandBuffer> submission,
    id<MTLTexture> source,id<MTLFence> orderingFence){
    auto &s=*impl_;
    std::unique_lock<std::mutex> guard(s.lock);
    if(!s.checkSource()||pid!=s.pid||processKey!=s.key||!source||!submission||!orderingFence||
       source.textureType!=MTLTextureType2D||source.mipmapLevelCount!=1||source.arrayLength!=1||
       source.sampleCount!=1||s.sequence==UINT64_MAX||s.outgoing.size()>=ASB_DIRECT_SLOTS)return false;
    const std::uint32_t format=source.pixelFormat==MTLPixelFormatBGRA8Unorm?87:
        source.pixelFormat==MTLPixelFormatRGBA8Unorm?28:
        source.pixelFormat==MTLPixelFormatRGBA16Float?10:0;
    if(!format)return false;
    try {
        if(!s.configure(source.device,static_cast<std::uint32_t>(source.width),static_cast<std::uint32_t>(source.height),format))return false;
        auto g=s.active;unsigned index=0;
        while(index<ASB_DIRECT_SLOTS&&g->slots[index].state.load(std::memory_order_acquire)!=Free)++index;
        if(index==ASB_DIRECT_SLOTS)return false;
        auto token=std::make_shared<Capture>(g,index);
        auto &slot=g->slots[index];slot.sequence=++s.sequence;slot.state.store(Writing,std::memory_order_release);
        guard.unlock();
        auto encoder=[submission blitCommandEncoder];if(!encoder)return false;
        [encoder waitForFence:orderingFence];
        [encoder copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
            sourceSize:MTLSizeMake(source.width,source.height,1) toTexture:slot.texture destinationSlice:0
            destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [encoder updateFence:orderingFence];[encoder endEncoding];
        [submission addCompletedHandler:^(id<MTLCommandBuffer> completed){token->finish(completed.status==MTLCommandBufferStatusCompleted);}];
        return true;
    }catch(const std::bad_alloc &){return false;}
}
}
