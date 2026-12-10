#include "gpupv-rpc.h"
#include "gpu-clock.h"
#include "backend-wire.h"
#include "metal-bridge-protocol.h"
#include "asb-mach-rendezvous.h"
#import <Metal/Metal.h>

#include <bsm/libbsm.h>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <libproc.h>
#include <sys/proc_info.h>
#include <mach/mach_param.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
volatile sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

class MachPortRight {
public:
    explicit MachPortRight(mach_port_right_t right) : right_(right) {}
    ~MachPortRight()
    {
        if (!MACH_PORT_VALID(name)) return;
        if (right_ == MACH_PORT_RIGHT_RECEIVE)
            mach_port_mod_refs(mach_task_self(), name, right_, -1);
        else
            mach_port_deallocate(mach_task_self(), name);
    }
    MachPortRight(const MachPortRight &) = delete;
    MachPortRight &operator=(const MachPortRight &) = delete;
    mach_port_t name = MACH_PORT_NULL;
private:
    mach_port_right_t right_;
};

const char *connectMachInbox(MachPortRight &inbox, bool &fatal)
{
    const char *value = std::getenv(ASB_GPU_RENDEZVOUS_SLOT_ENV);
    if (!value) return nullptr;
    const int slot = value[0] >= '0' && value[0] <= '2' && !value[1] ? value[0] - '0' : -1;
    if (unsetenv(ASB_GPU_RENDEZVOUS_SLOT_ENV) != 0)
        return "cannot clear the worker launch marker";
    if (slot < 0) return "invalid inherited port slot";

    const pid_t parent = getppid();
    const auto task = mach_task_self();
    mach_port_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    if (mach_ports_lookup(task, &ports, &count) != KERN_SUCCESS)
        return "cannot look up inherited ports";
    MachPortRight bootstrap(MACH_PORT_RIGHT_SEND);
    kern_return_t registration = KERN_INVALID_ARGUMENT;
    if (ports && count <= TASK_PORT_REGISTER_MAX && static_cast<unsigned>(slot) < count) {
        bootstrap.name = ports[slot];
        ports[slot] = MACH_PORT_NULL;
        registration = mach_ports_register(task, ports, count);
    }
    if (ports) {
        for (mach_msg_type_number_t i = 0; i < count; ++i)
            if (MACH_PORT_VALID(ports[i])) mach_port_deallocate(task, ports[i]);
        vm_deallocate(task, reinterpret_cast<vm_address_t>(ports), count * sizeof(*ports));
    }
    if (registration != KERN_SUCCESS) {
        fatal = MACH_PORT_VALID(bootstrap.name);
        return "cannot clear the inherited port slot";
    }
    if (!MACH_PORT_VALID(bootstrap.name) || parent <= 1)
        return "no inherited coordinator port or parent";

    MachPortRight replyPort(MACH_PORT_RIGHT_RECEIVE);
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &replyPort.name) != KERN_SUCCESS)
        return "cannot allocate a reply port";
    mach_msg_header_t hello{};
    hello.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    hello.msgh_size = sizeof(hello);
    hello.msgh_remote_port = bootstrap.name;
    hello.msgh_local_port = replyPort.name;
    hello.msgh_id = ASB_GPU_RENDEZVOUS_WORKER;
    constexpr mach_msg_timeout_t timeout = 5000;
    if (mach_msg(&hello, MACH_SEND_MSG | MACH_SEND_TIMEOUT | MACH_SEND_INTERRUPT,
        sizeof(hello), 0, MACH_PORT_NULL, timeout, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
        return "cannot send the coordinator hello";

    struct {
        AsbGpuMachPortMessage message;
        mach_msg_audit_trailer_t trailer;
    } reply{};
    static_assert(offsetof(decltype(reply), trailer) == sizeof(AsbGpuMachPortMessage));
    auto &message = reply.message;
    const mach_msg_option_t receive = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_INTERRUPT |
        MACH_RCV_LARGE | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
        MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    const auto result = mach_msg(&message.header, receive, 0, sizeof(reply), replyPort.name,
        timeout, MACH_PORT_NULL);
    if (result != MACH_MSG_SUCCESS) {
        if ((result & ~MACH_MSG_MASK) == MACH_RCV_BODY_ERROR) mach_msg_destroy(&message.header);
        return "cannot receive a coordinator reply";
    }
    const auto &header = message.header;
    const auto &trailer = reply.trailer;
    mach_port_type_t type = 0;
    if (header.msgh_id != ASB_GPU_RENDEZVOUS_REPLY || header.msgh_size != sizeof(message) ||
        !(header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        MACH_MSGH_BITS_REMOTE(header.msgh_bits) != 0 || header.msgh_remote_port != MACH_PORT_NULL ||
        MACH_MSGH_BITS_LOCAL(header.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
        MACH_MSGH_BITS_VOUCHER(header.msgh_bits) != 0 || header.msgh_voucher_port != MACH_PORT_NULL ||
        header.msgh_local_port != replyPort.name || message.body.msgh_descriptor_count != 1 ||
        message.port.type != MACH_MSG_PORT_DESCRIPTOR || message.port.disposition != MACH_MSG_TYPE_PORT_SEND ||
        !MACH_PORT_VALID(message.port.name) || trailer.msgh_trailer_type != MACH_MSG_TRAILER_FORMAT_0 ||
        trailer.msgh_trailer_size != sizeof(trailer) || audit_token_to_pid(trailer.msgh_audit) != parent ||
        getppid() != parent || mach_port_type(task, message.port.name, &type) != KERN_SUCCESS ||
        !(type & MACH_PORT_TYPE_SEND)) {
        mach_msg_destroy(&message.header);
        return "invalid coordinator reply";
    }
    inbox.name = message.port.name;
    return nullptr;
}

bool transfer(int fd, void *data, std::size_t bytes, bool write)
{
    auto *cursor = static_cast<std::byte *>(data);
    while (bytes) {
        const auto count = write ? send(fd, cursor, bytes, 0) : recv(fd, cursor, bytes, 0);
        if (count < 0 && errno == EINTR && !stopping)
            continue;
        if (count <= 0)
            return false;
        cursor += count;
        bytes -= static_cast<std::size_t>(count);
    }
    return true;
}

int openControl(const char *poolPath, bool secondary)
{
    std::string path(poolPath);
    auto separator = path.find_last_of('/');
    if (separator == std::string::npos)
        return -1;
    path.resize(separator + 1);
    path += secondary ? "gpu-control-test.sock" : "gpu-control.sock";
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path))
        return -1;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
        connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address))) {
        close(fd);
        return -1;
    }
    return fd;
}

class CompletionWakePipe {
public:
    CompletionWakePipe()
    {
        int fds[2];
        if(pipe(fds)!=0)return;
        for(const auto fd:fds){
            if(fcntl(fd,F_SETFD,FD_CLOEXEC)<0||fcntl(fd,F_SETFL,O_NONBLOCK)<0){
                close(fds[0]);close(fds[1]);return;
            }
        }
        read_=fds[0];write_=fds[1];
    }
    ~CompletionWakePipe() { if(read_>=0){close(read_);close(write_);} }
    CompletionWakePipe(const CompletionWakePipe &)=delete;
    CompletionWakePipe &operator=(const CompletionWakePipe &)=delete;
    int readFd() const { return read_; }
    void drain() const
    {
        char bytes[4096];
        while (read(read_,bytes,sizeof(bytes))<0&&errno==EINTR&&!stopping) {}
    }
    void wake() const
    {
        const char value=1;
        while (write(write_,&value,sizeof(value))<0&&errno==EINTR) {}
    }
private:
    int read_=-1,write_=-1;
};

// GPU completion and Metal storage deallocation may notify from separate
// native threads. Keep the socket alive and serialize complete messages.
class ControlChannel {
public:
    explicit ControlChannel(int fd) : fd_(fd) {}
    ~ControlChannel() { close(fd_); }
    bool sendMessage(const AsbGpuControlMessage &message)
    {
        std::lock_guard<std::mutex> guard(writeMutex_);
        if (closed_)
            return false;
        auto copy = message;
        return transfer(fd_, &copy, sizeof(copy), true);
    }
    bool receiveMessage(AsbGpuControlMessage &message, int &memoryFd,
                        std::vector<AsbGpuSystemMemoryRange> &ranges)
    {
        memoryFd=-1;
        ranges.clear();
        const auto reject=[&]{
            if(memoryFd>=0)close(memoryFd);
            memoryFd=-1;
            return false;
        };
        std::size_t received=0;
        while(received<sizeof(message)){
            iovec data{reinterpret_cast<std::byte *>(&message)+received,sizeof(message)-received};
            alignas(cmsghdr) unsigned char ancillary[CMSG_SPACE(sizeof(int)*2)]{};
            msghdr packet{};
            packet.msg_iov=&data;packet.msg_iovlen=1;
            packet.msg_control=ancillary;packet.msg_controllen=sizeof(ancillary);
            const auto n=recvmsg(fd_,&packet,0);
            if(n<0&&errno==EINTR&&!stopping)continue;
            if(n<=0)return reject();
            bool invalid=(packet.msg_flags&MSG_CTRUNC)!=0;
            for(auto *cm=CMSG_FIRSTHDR(&packet);cm;cm=CMSG_NXTHDR(&packet,cm)){
                if(cm->cmsg_level!=SOL_SOCKET||cm->cmsg_type!=SCM_RIGHTS||
                    cm->cmsg_len<CMSG_LEN(0)||(cm->cmsg_len-CMSG_LEN(0))%sizeof(int)){
                    invalid=true;continue;
                }
                const auto count=(cm->cmsg_len-CMSG_LEN(0))/sizeof(int);
                for(std::size_t i=0;i<count;++i){
                    int fd=-1;std::memcpy(&fd,CMSG_DATA(cm)+i*sizeof(fd),sizeof(fd));
                    if(memoryFd>=0||received||fd<0){if(fd>=0)close(fd);invalid=true;}
                    else memoryFd=fd;
                }
            }
            if(invalid)return reject();
            received+=static_cast<std::size_t>(n);
        }
        if(message.type!=ASB_GPU_CONTROL_PREPARE_SYSTEM_HEAP)
            return memoryFd<0||reject();
        uid_t peerUid=0;gid_t peerGid=0;
        struct stat info{};
        struct pshm_fdinfo shm{};
        const auto page=static_cast<std::uint64_t>(getpagesize());
        if(memoryFd<0||!geteuid()||getuid()!=geteuid()||
            getpeereid(fd_,&peerUid,&peerGid)||peerUid!=geteuid()||
            fcntl(memoryFd,F_SETFD,FD_CLOEXEC)<0||fstat(memoryFd,&info)||
            proc_pidfdinfo(getpid(),memoryFd,PROC_PIDFDPSHMINFO,&shm,sizeof(shm))!=sizeof(shm)||
            message.magic!=ASB_GPU_CONTROL_MAGIC||message.version!=ASB_GPU_CONTROL_VERSION||
            !message.object||message.object%page||info.st_size<0||
            message.object>static_cast<std::uint64_t>(info.st_size)||
            !message.value||message.value>message.object/page||
            message.value>SIZE_MAX/sizeof(AsbGpuSystemMemoryRange))return reject();
        try{ranges.resize(static_cast<std::size_t>(message.value));}
        catch(const std::bad_alloc &){return reject();}
        return transfer(fd_,ranges.data(),ranges.size()*sizeof(ranges[0]),false)||reject();
    }
    enum Readiness { ControlReady=1, CompletionReady=2 };
    int waitReadable(int milliseconds,asb::ViewerBridge *viewer,int wakeFd)
    {
        pollfd descriptors[3]={{fd_,POLLIN,0},{viewer?viewer->pollFd():-1,viewer?viewer->pollEvents():short(0),0},{wakeFd,POLLIN,0}};
        int result;
        do {
            result = poll(descriptors, 3, milliseconds);
        } while (result < 0 && errno == EINTR && !stopping);
        if(result<0||(descriptors[0].revents&(POLLERR|POLLHUP|POLLNVAL)))return -1;
        if(viewer&&descriptors[1].revents)viewer->service();
        return (descriptors[0].revents&POLLIN?ControlReady:0)|
            (descriptors[2].revents&POLLIN?CompletionReady:0);
    }
    void shutdownChannel()
    {
        std::lock_guard<std::mutex> guard(writeMutex_);
        closed_ = true;
        shutdown(fd_, SHUT_RDWR);
    }
private:
    int fd_;
    std::mutex writeMutex_;
    bool closed_ = false;
};
}

int main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], ASB_GPU_RENDEZVOUS_VERSION_ARG))
        return std::fputs(ASB_GPU_RENDEZVOUS_VERSION_TEXT, stdout) < 0 ? 1 : 0;
    @autoreleasepool {
        if (argc != 3 && (argc != 4 || std::strcmp(argv[3], "--secondary"))) {
            std::fprintf(stderr, "usage: asb-metal-gpu-worker <ivshmem.bin> <primary-surfaces.bin> [--secondary]\n");
            return 2;
        }
        struct sigaction action{};
        action.sa_handler = stop;
        sigemptyset(&action.sa_mask);
        sigaction(SIGTERM, &action, nullptr);
        sigaction(SIGINT, &action, nullptr);
        MachPortRight machInbox(MACH_PORT_RIGHT_SEND);
        bool fatalMachError = false;
        if (const char *error = connectMachInbox(machInbox, fatalMachError)) {
            std::fprintf(stderr, "Split Metal worker Mach rendezvous unavailable: %s\n", error);
            if (fatalMachError) return 1;
        }
        const int poolFile = open(argv[2], O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (poolFile < 0) {
            std::perror("open GPU-PV pool");
            return 1;
        }
        struct stat info{};
        if (fstat(poolFile, &info) || !S_ISREG(info.st_mode) || info.st_size < ASB_SURFACE_POOL_DATA) {
            close(poolFile);
            return 1;
        }
        const auto mappingBytes = static_cast<std::size_t>(info.st_size);
        void *pool = mmap(nullptr, mappingBytes, PROT_READ | PROT_WRITE, MAP_SHARED, poolFile, 0);
        close(poolFile);
        if (pool == MAP_FAILED) {
            std::perror("map GPU-PV pool");
            return 1;
        }
        auto poolOwner = std::shared_ptr<void>(pool, [mappingBytes](void *address) {
            munmap(address, mappingBytes);
        });
        AsbSurfacePoolHeader header{};
        asb_gpu_read(&header, pool, sizeof(header));
        asb_gpu_barrier();
        std::uint32_t dataOffset = 0;
        if (header.magic != ASB_SURFACE_POOL_MAGIC || !header.epoch ||
            !asb_surface_pool_header_layout(&header, &dataOffset) || header.bytes > mappingBytes ||
            !(header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_LEASES)) {
            return 1;
        }
        const auto poolBytes=static_cast<std::size_t>(header.bytes);
        std::shared_ptr<AsbGpuBudgetPage> budget;
        if (header.features & ASB_SURFACE_POOL_FEATURE_DEDICATED_LIMIT) {
            if (poolBytes % ASB_GPU_BUDGET_PAGE_SIZE || mappingBytes-poolBytes!=ASB_GPU_BUDGET_PAGE_SIZE)
                return 1;
            auto *page=reinterpret_cast<AsbGpuBudgetPage *>(static_cast<std::byte *>(pool)+poolBytes);
            if (page->magic!=ASB_GPU_BUDGET_MAGIC || page->epoch!=header.epoch ||
                !page->capacity||page->capacity>poolBytes-dataOffset ||
                __atomic_load_n(&page->committed,__ATOMIC_ACQUIRE)>page->capacity)
                return 1;
            budget=std::shared_ptr<AsbGpuBudgetPage>(poolOwner,page);
        } else if (poolBytes!=mappingBytes) {
            return 1;
        }
        const bool secondary = argc == 4;
        if (secondary)
            asb::DeviceService::useSecondaryObjectNamespace();
        int fd = openControl(argv[2], secondary);
        if (fd < 0) {
            std::perror("connect GPU-PV control");
            return 1;
        }
        auto channel = std::make_shared<ControlChannel>(fd);
        auto viewer=std::make_shared<asb::ViewerBridge>();
        if(!viewer->open(argv[2],secondary)){
            std::fprintf(stderr,"Cannot open the native direct-viewer endpoint\n");
            viewer.reset();
        }
        // Shared resources import the same physical GPU-PV storage.
        // The actual transport arena's native anchor and slice retirement
        // contract are implemented by the new independent service.
        const bool clock = (header.features & ASB_SURFACE_POOL_FEATURE_CLOCK_CONTROL) &&
            asb::nativeClockAvailable();
        const bool externalHeap = (header.features & ASB_SURFACE_POOL_FEATURE_EXTERNAL_HEAP) &&
            MACH_PORT_VALID(machInbox.name);
        AsbGpuControlMessage hello{ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION,
            ASB_GPU_CONTROL_HELLO, header.epoch, 0, 0, 0, 0, ASB_GPU_RPC_MAGIC,
            ASB_GPU_RPC_FEATURE | ASB_D3D_FEATURE_SURFACE_ADMISSION | ASB_D3D_FEATURE_SHARED_BUFFERS |
                ASB_D3D_FEATURE_SHARED_BUFFER_SLICES |
                ASB_D3D_FEATURE_QUEUE_PROGRESS | ASB_GPU_CONTROL_FEATURE_BLIT | ASB_GPU_CONTROL_FEATURE_MEMORY_INFO |
                ASB_GPU_CONTROL_FEATURE_QUEUE_FAILURE |
                ((header.features & ASB_SURFACE_POOL_FEATURE_BACKING_ACCOUNTING) ? ASB_GPU_CONTROL_FEATURE_BACKING_ACCOUNTING : 0) |
                ((header.features & ASB_SURFACE_POOL_FEATURE_EXACT_RPC_PROCESS) ? ASB_GPU_CONTROL_FEATURE_EXACT_RPC_PROCESS : 0) |
                ((header.features & ASB_SURFACE_POOL_FEATURE_CLIENT_EXIT) ? ASB_GPU_CONTROL_FEATURE_CLIENT_EXIT : 0) |
                (budget ? ASB_GPU_CONTROL_FEATURE_DEDICATED_LIMIT : 0) |
                (clock ? ASB_GPU_CONTROL_FEATURE_CLOCK : 0) |
                (externalHeap ? ASB_GPU_CONTROL_FEATURE_EXTERNAL_HEAP : 0) |
                ((header.features & ASB_SURFACE_POOL_FEATURE_SYSTEM_MEMORY) ? ASB_GPU_CONTROL_FEATURE_SYSTEM_MEMORY : 0) |
                ((header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION) ? ASB_GPU_CONTROL_FEATURE_NATIVE_ALLOCATION : 0) |
                ((budget && (header.features & ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET)) ? ASB_GPU_CONTROL_FEATURE_SHARED_BUDGET : 0)};
        int status = 0;
        {
            auto wakePipe=std::make_shared<CompletionWakePipe>();
            asb::SubmissionQueue::CompletionWake wake;
            if(wakePipe->readFd()>=0){
                wake=std::make_shared<const std::function<void()>>([weak=std::weak_ptr<CompletionWakePipe>(wakePipe)]{
                    if(const auto pipe=weak.lock())pipe->wake();
                });
            }
            asb::GpuPvRpc endpoint(poolOwner, poolBytes, [channel](const AsbGpuControlMessage &message) {
                return channel->sendMessage(message);
            },viewer,std::move(wake),externalHeap ? machInbox.name : MACH_PORT_NULL,budget);
            if (!endpoint.initialized()) return 1;
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device) {
                std::fprintf(stderr, "App Sandbox Metal GPU could not find a Metal device\n");
                return 1;
            }
            const auto workingSet = device.recommendedMaxWorkingSetSize;
            [device release];
            if (!secondary && (budget?budget->capacity:poolBytes-dataOffset) > workingSet) {
                std::fprintf(stderr, "App Sandbox Metal GPU cannot accept the requested dedicated capacity\n");
                return 1;
            }
            if (budget && (header.features & ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET)) {
                auto capacity=__atomic_load_n(&budget->shared_capacity,__ATOMIC_ACQUIRE);
                const auto available=workingSet>budget->capacity?(workingSet-budget->capacity)&~UINT64_C(65535):0;
                while(capacity>available &&
                    !__atomic_compare_exchange_n(&budget->shared_capacity,&capacity,available,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {}
            }
            if (!channel->sendMessage(hello)) return 1;
            if (MACH_PORT_VALID(machInbox.name))
                std::fprintf(stderr, "App Sandbox Metal GPU connected to the QEMU Mach rendezvous\n");
            std::fprintf(stderr, "App Sandbox Metal GPU connected; pool epoch=%llu bytes=%zu\n",
                static_cast<unsigned long long>(header.epoch), poolBytes);
            while (!stopping) {
                @autoreleasepool {
                    if (!endpoint.pollQueues()) {
                        status = 1;
                        break;
                    }
                    // Keep actual GPU timelines progressing even when the
                    // guest is blocked waiting for a fence rather than RPC.
                    if(viewer)viewer->publish();
                    const int ready = channel->waitReadable(endpoint.hasPendingQueues()||(viewer&&viewer->pending())?2:-1,viewer.get(),wakePipe->readFd());
                    if (ready < 0)
                        break;
                    if(ready&ControlChannel::CompletionReady){
                        wakePipe->drain();
                        if(!(ready&ControlChannel::ControlReady))continue;
                        if(!endpoint.pollQueues()){
                            status=1;break;
                        }
                    }
                    if (!(ready&ControlChannel::ControlReady))
                        continue;
                    AsbGpuControlMessage message{};
                    int memoryFd=-1;
                    std::vector<AsbGpuSystemMemoryRange> systemRanges;
                    if (!channel->receiveMessage(message,memoryFd,systemRanges))
                        break;
                    if (message.magic != ASB_GPU_CONTROL_MAGIC ||
                        message.version != ASB_GPU_CONTROL_VERSION ||
                        message.epoch != header.epoch ||
                        (message.reserved && message.type != ASB_GPU_CONTROL_RPC_CALL)) {
                        std::fprintf(stderr, "Invalid GPU-PV control message: type=%u magic=0x%llx version=%u epoch=%llu reserved=%u\n",
                            message.type, static_cast<unsigned long long>(message.magic), message.version,
                            static_cast<unsigned long long>(message.epoch), message.reserved);
                        if(memoryFd>=0)close(memoryFd);
                        status = 1;
                        break;
                    }
                    if (message.type == ASB_GPU_CONTROL_PROCESS_EXIT) {
                        if (!endpoint.reapExitedProcesses()) {
                            status = 1;
                            break;
                        }
                        continue;
                    }
                    const bool handled=endpoint.handle(message,memoryFd,systemRanges);
                    if(memoryFd>=0)close(memoryFd);
                    if (!handled) {
                        std::fprintf(stderr, "Unsupported GPU-PV notification %u\n", message.type);
                        status = 1;
                        break;
                    }
                }
            }
        }
        channel->shutdownChannel();
        return status;
    }
}
