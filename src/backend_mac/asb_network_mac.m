#import "asb_network_mac.h"
#include "asb_events.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xpc/xpc.h>

static NSError *NetworkError(NSString *operation, NSInteger status) {
    return [NSError errorWithDomain:@"AppSandbox.Network" code:status
        userInfo:@{NSLocalizedDescriptionKey:
            [NSString stringWithFormat:@"%@: %ld", operation, (long)status]}];
}

static void NetworkLog(NSString *message) {
    CoreVmEvent event = { .type = CORE_VM_EVENT_LOG, .str_value = message.UTF8String };
    asb_events_emit(&event);
}

@implementation AsbNatNetwork {
    vmnet_network_ref _network;
    NSString *_subnet;
}
static AsbNatNetwork *g_network;

+ (instancetype)sharedNetworkWithError:(NSError **)error {
    @synchronized(self) {
        if (g_network) return g_network;
        vmnet_return_t status;
        vmnet_network_configuration_ref config =
            vmnet_network_configuration_create(VMNET_SHARED_MODE, &status);
        if (!config) {
            if (error) *error = NetworkError(@"Create NAT configuration", status);
            return nil;
        }
        vmnet_network_ref network = vmnet_network_create(config, &status);
        CFRelease(config);
        if (!network) {
            if (error) *error = NetworkError(@"Create shared NAT network", status);
            return nil;
        }
        AsbNatNetwork *owner = [[self alloc] init];
        owner->_network = network;
        struct in_addr subnet, mask;
        vmnet_network_get_ipv4_subnet(network, &subnet, &mask);
        char address[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &subnet, address, sizeof(address));
        owner->_subnet = [NSString stringWithFormat:@"%s/%d", address,
                         __builtin_popcount(ntohl(mask.s_addr))];
        g_network = owner;
        NetworkLog([NSString stringWithFormat:@"[NAT] Shared guest network %@", owner.subnet]);
        return owner;
    }
}
+ (void)reset { @synchronized(self) { g_network = nil; } }
- (vmnet_network_ref)network { return _network; }
- (NSString *)subnet { return _subnet; }
- (void)dealloc { if (_network) CFRelease(_network); }
@end

enum { kFrameLimit = 65536, kPendingLimit = 2 * 1024 * 1024, kBatch = 32 };
static char kPortQueue;

@interface AsbNatPort () {
    AsbNatNetwork *_owner;
    NSString *_name;
    dispatch_queue_t _queue;
    interface_ref _interface;
    BOOL _starting, _closed, _writeResumed, _datagram;
    NSURL *_workerURL;
    uid_t _workerUID;
    gid_t _workerGID;
    NSTask *_workerTask;
    dispatch_source_t _workerReadySource;
    uint32_t _workerStatus;
    size_t _workerStatusBytes;
    BOOL _usesVhostUser;
    int _fd;
    size_t _maxPacket;
    int _readBatch;
    NSFileHandle *_childHandle;
    dispatch_source_t _readSource, _writeSource;
    NSMutableData *_input, *_output, *_packets;
    NSUInteger _outputOffset;
    void (^_completion)(NSError *);
}
- (void)stopOnQueue;
- (void)startLegacy;
- (void)startWorker;
@end

static void StopPort(void *context) { [(__bridge AsbNatPort *)context stopOnQueue]; }

@implementation AsbNatPort
- (instancetype)initWithNetwork:(AsbNatNetwork *)network name:(NSString *)name error:(NSError **)error {
    return [self initWithNetwork:network name:name datagram:NO error:error];
}

- (instancetype)initWithNetwork:(AsbNatNetwork *)network name:(NSString *)name
                      workerURL:(NSURL *)workerURL ownerUID:(uid_t)uid ownerGID:(gid_t)gid
                          error:(NSError **)error {
    if ((self = [self initWithNetwork:network name:name datagram:NO error:error])) {
        _workerURL = workerURL;
        _workerUID = uid;
        _workerGID = gid;
    }
    return self;
}

- (instancetype)initWithNetwork:(AsbNatNetwork *)network name:(NSString *)name
                      datagram:(BOOL)datagram error:(NSError **)error {
    if (!(self = [super init])) return nil;
    _fd = -1;
    _datagram = datagram;
    _owner = network;
    _name = [name copy];
    _queue = dispatch_queue_create("app.appsandbox.nat-port", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(_queue, &kPortQueue, (__bridge void *)self, NULL);
    if (![self createSocketWithError:error]) return nil;
    _input = [NSMutableData data];
    _output = [NSMutableData data];
    return self;
}

- (BOOL)createSocketWithError:(NSError **)error {
    int sockets[2];
    if (socketpair(AF_UNIX, _datagram ? SOCK_DGRAM : SOCK_STREAM, 0, sockets) != 0) {
        if (error) *error = NetworkError(@"Create guest network socket", errno);
        return NO;
    }
    _fd = sockets[0];
    _childHandle = [[NSFileHandle alloc] initWithFileDescriptor:sockets[1] closeOnDealloc:YES];
    if (_datagram) {
        int sendSize = 64 * 1024, receiveSize = 256 * 1024;
        for (int i = 0; i < 2; i++) {
            if (setsockopt(sockets[i], SOL_SOCKET, SO_SNDBUF, &sendSize, sizeof(sendSize)) != 0 ||
                setsockopt(sockets[i], SOL_SOCKET, SO_RCVBUF, &receiveSize, sizeof(receiveSize)) != 0) {
                if (error) *error = NetworkError(@"Configure installer network buffers", errno);
                return NO;
            }
        }
    }
    int one = 1;
    if (fcntl(_fd, F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(_fd, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(sockets[1], F_SETFD, FD_CLOEXEC) < 0 ||
        setsockopt(_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0) {
        if (error) *error = NetworkError(@"Configure guest network socket", errno);
        return NO;
    }
    return YES;
}

- (void)finish:(NSError *)error {
    void (^completion)(NSError *) = _completion;
    _completion = nil;
    if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(error); });
}

- (void)startWithCompletion:(void (^)(NSError *))completion {
    dispatch_async(_queue, ^{
        if (self->_closed || self->_starting || self->_interface || self->_workerTask) {
            dispatch_async(dispatch_get_main_queue(), ^{
                completion(NetworkError(@"Guest network port is unavailable", ECANCELED));
            });
            return;
        }
        self->_completion = [completion copy];
        self->_starting = YES;
        if (self->_workerURL && self->_workerUID) [self startWorker];
        else [self startLegacy];
    });
}

- (BOOL)usesVhostUser {
    __block BOOL ready;
    dispatch_sync(_queue, ^{ ready = self->_usesVhostUser; });
    return ready;
}

- (void)cancelWorkerReadySource {
    if (_workerReadySource) {
        dispatch_source_cancel(_workerReadySource);
        _workerReadySource = nil;
    }
}

- (void)stopWorker {
    [self cancelWorkerReadySource];
    NSTask *task = _workerTask;
    _workerTask = nil;
    if (task.isRunning) [task terminate];
}

- (void)fallBackFromWorker:(NSInteger)status {
    if (_closed || !_completion) return;
    NetworkLog([NSString stringWithFormat:@"[%@] Direct vmnet unavailable (%ld); using stream networking", _name, (long)status]);
    [self stopWorker];
    if (_fd >= 0) { close(_fd); _fd = -1; }
    [_childHandle closeFile]; _childHandle = nil;
    NSError *error = nil;
    if (![self createSocketWithError:&error]) {
        [self finish:error];
        [self stopOnQueue];
        return;
    }
    [self startLegacy];
}

- (void)readWorkerStatus:(int)fd {
    if (!_starting || _closed || !_workerReadySource) return;
    ssize_t n = recv(fd, (char *)&_workerStatus + _workerStatusBytes, sizeof(_workerStatus) - _workerStatusBytes, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (n <= 0) { [self fallBackFromWorker:n < 0 ? errno : ECONNRESET]; return; }
    _workerStatusBytes += n;
    if (_workerStatusBytes != sizeof(_workerStatus)) return;
    uint32_t status = ntohl(_workerStatus);
    if (status) { [self fallBackFromWorker:status]; return; }
    [self cancelWorkerReadySource];
    _starting = NO;
    _usesVhostUser = YES;
    NetworkLog([NSString stringWithFormat:@"[%@] Direct vmnet network worker attached (pid %d)", _name, _workerTask.processIdentifier]);
    [self finish:nil];
}

- (void)startWorker {
    vmnet_return_t status = VMNET_FAILURE;
    xpc_object_t serialized = vmnet_network_copy_serialization(_owner.network, &status);
    if (!serialized) { [self fallBackFromWorker:status]; return; }
    if (xpc_get_type(serialized) != XPC_TYPE_DICTIONARY || !xpc_dictionary_get_count(serialized)) {
        [self fallBackFromWorker:ENOTSUP]; return;
    }
    NSMutableDictionary<NSString *, NSData *> *dictionary = [NSMutableDictionary dictionary];
    __block size_t total = 0;
    BOOL supported = xpc_dictionary_apply(serialized, ^bool(const char *key, xpc_object_t value) {
        if (xpc_get_type(value) != XPC_TYPE_DATA) return false;
        size_t length = xpc_data_get_length(value);
        NSString *name = @(key);
        if (!name || length > kFrameLimit - total) return false;
        total += length;
        dictionary[name] = [NSData dataWithBytes:xpc_data_get_bytes_ptr(value) length:length];
        return true;
    });
    NSData *data = supported ? [NSPropertyListSerialization dataWithPropertyList:dictionary format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL] : nil;
    if (!data.length || data.length > kFrameLimit) { [self fallBackFromWorker:ENOTSUP]; return; }
    int fd = _childHandle.fileDescriptor;
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) { [self fallBackFromWorker:errno]; return; }
    uint32_t length = htonl((uint32_t)data.length);
    struct iovec vectors[2] = {{&length, sizeof(length)}, {(void *)data.bytes, data.length}};
    struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2};
    ssize_t written = sendmsg(fd, &message, MSG_DONTWAIT);
    if (written != (ssize_t)(sizeof(length) + data.length)) {
        [self fallBackFromWorker:written < 0 ? errno : EIO]; return;
    }
    int readyFd = dup(fd);
    if (readyFd < 0) { [self fallBackFromWorker:errno]; return; }
    if (fcntl(readyFd, F_SETFD, FD_CLOEXEC) < 0) { int err = errno; close(readyFd); [self fallBackFromWorker:err]; return; }
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = _workerURL;
    task.arguments = @[[NSString stringWithFormat:@"%u", (unsigned)_workerUID], [NSString stringWithFormat:@"%u", (unsigned)_workerGID]];
    task.environment = @{ @"PATH": @"/usr/bin:/bin:/usr/sbin:/sbin", @"LANG": @"en_US.UTF-8" };
    NSFileHandle *workerHandle = [[NSFileHandle alloc] initWithFileDescriptor:_fd closeOnDealloc:YES];
    task.standardInput = workerHandle;
    _workerTask = task;
    __weak AsbNatPort *weakPort = self;
    task.terminationHandler = ^(NSTask *t) {
        AsbNatPort *port = weakPort;
        if (!port) return;
        dispatch_async(port->_queue, ^{
            if (port->_closed || port->_workerTask != t) return;
            if (port->_starting) [port fallBackFromWorker:ECONNRESET];
            else [port fail:NetworkError(@"Direct vmnet worker exited", t.terminationStatus)];
        });
    };
    NSError *launchError = nil;
    BOOL launched = [task launchAndReturnError:&launchError];
    [workerHandle closeFile]; _fd = -1;
    if (!launched) { close(readyFd); [self fallBackFromWorker:launchError.code]; return; }
    _workerReadySource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, readyFd, 0, _queue);
    if (!_workerReadySource) { close(readyFd); [self fallBackFromWorker:ENOMEM]; return; }
    dispatch_source_set_event_handler(_workerReadySource, ^{ [weakPort readWorkerStatus:readyFd]; });
    dispatch_source_set_cancel_handler(_workerReadySource, ^{ close(readyFd); });
    dispatch_resume(_workerReadySource);
    __weak NSTask *weakTask = task;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), _queue, ^{
        AsbNatPort *port = weakPort;
        if (port && !port->_closed && port->_starting && weakTask && port->_workerTask == weakTask)
            [port fallBackFromWorker:ETIMEDOUT];
    });
}

- (void)startLegacy {
    xpc_object_t desc = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_bool(desc, vmnet_allocate_mac_address_key, false);
    xpc_dictionary_set_bool(desc, vmnet_enable_isolation_key, false);
    self->_interface = vmnet_interface_start_with_network(self->_owner.network, desc, self->_queue,
        ^(vmnet_return_t status, xpc_object_t parameters) {
            self->_starting = NO;
            if (self->_closed) { [self releaseInterface]; return; }
            if (status != VMNET_SUCCESS) {
                [self finish:NetworkError(@"Attach guest to shared NAT", status)];
                [self stopOnQueue];
                return;
            }
            self->_maxPacket = xpc_dictionary_get_uint64(parameters, vmnet_max_packet_size_key);
            uint64_t readLimit = xpc_dictionary_get_uint64(parameters, vmnet_read_max_packets_key);
            self->_readBatch = (int)MIN((uint64_t)kBatch, readLimit ? readLimit : 1);
            if (self->_maxPacket < 14 || self->_maxPacket > kFrameLimit) {
                [self finish:NetworkError(@"Invalid NAT frame size", EINVAL)];
                [self stopOnQueue];
                return;
            }
            self->_packets = [NSMutableData dataWithLength:self->_maxPacket * kBatch];
            [self installSources];
            __weak AsbNatPort *weakPort = self;
            vmnet_return_t result = vmnet_interface_set_event_callback(self->_interface,
                VMNET_INTERFACE_PACKETS_AVAILABLE, self->_queue,
                ^(interface_event_t events, xpc_object_t event) {
                    (void)events; (void)event;
                    [weakPort readNetwork];
                });
            if (result != VMNET_SUCCESS) {
                [self finish:NetworkError(@"Watch guest NAT interface", result)];
                [self stopOnQueue];
                return;
            }
            [self finish:nil];
        });
    if (!self->_interface) {
        self->_starting = NO;
        [self finish:NetworkError(@"Start guest NAT interface", VMNET_FAILURE)];
        [self stopOnQueue];
    }
    __weak AsbNatPort *weakPort = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), self->_queue, ^{
        AsbNatPort *port = weakPort;
        if (port && port->_completion) {
            [port finish:NetworkError(@"Timed out attaching guest to NAT", ETIMEDOUT)];
            [port stopOnQueue];
        }
    });
}

- (void)installSources {
    int fd = _fd;
    dispatch_group_t cancelled = dispatch_group_create();
    _readSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, fd, 0, _queue);
    _writeSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_WRITE, fd, 0, _queue);
    __weak AsbNatPort *weakPort = self;
    dispatch_source_set_event_handler(_readSource, ^{ [weakPort readGuest]; });
    dispatch_source_set_event_handler(_writeSource, ^{ [weakPort flushOutput]; });
    dispatch_group_enter(cancelled);
    dispatch_group_enter(cancelled);
    dispatch_source_set_cancel_handler(_readSource, ^{ dispatch_group_leave(cancelled); });
    dispatch_source_set_cancel_handler(_writeSource, ^{ dispatch_group_leave(cancelled); });
    dispatch_group_notify(cancelled, _queue, ^{ close(fd); });
    dispatch_resume(_readSource);
}

- (void)flushOutput {
    if (_closed) return;
    while (_outputOffset < _output.length) {
        const char *bytes = (const char *)_output.bytes + _outputOffset;
        size_t length = _output.length - _outputOffset;
        if (_datagram) {
            uint32_t header;
            memcpy(&header, bytes, sizeof(header));
            length = ntohl(header);
            bytes += sizeof(header);
        }
        ssize_t sent = send(_fd, bytes, length, 0);
        if (sent > 0) {
            if (_datagram && (size_t)sent != length) {
                [self fail:NetworkError(@"Incomplete guest network datagram", EIO)]; return;
            }
            _outputOffset += (NSUInteger)sent + (_datagram ? 4 : 0);
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        [self fail:NetworkError(@"Guest network socket disconnected", sent < 0 ? errno : EPIPE)];
        return;
    }
    BOOL pending = _outputOffset < _output.length;
    if (!pending) { _output.length = 0; _outputOffset = 0; }
    if (pending && !_writeResumed) { _writeResumed = YES; dispatch_resume(_writeSource); }
    if (!pending && _writeResumed) { _writeResumed = NO; dispatch_suspend(_writeSource); }
}

- (void)readNetwork {
    if (_closed || !_interface) return;
    for (int batch = 0; batch < 64; batch++) {
        struct iovec vectors[kBatch];
        struct vmpktdesc packets[kBatch];
        for (int i = 0; i < _readBatch; i++) {
            vectors[i] = (struct iovec){ (char *)_packets.mutableBytes + i * _maxPacket, _maxPacket };
            packets[i] = (struct vmpktdesc){ _maxPacket, &vectors[i], 1, 0 };
        }
        int count = _readBatch;
        vmnet_return_t status = vmnet_read(_interface, packets, &count);
        if (status != VMNET_SUCCESS) {
            NetworkLog([NSString stringWithFormat:@"[%@] NAT receive failed: %u", _name, status]);
            [self fail:NetworkError(@"Read shared NAT interface", status)]; return;
        }
        if (!count) return;
        if (_outputOffset) {
            [_output replaceBytesInRange:NSMakeRange(0, _outputOffset) withBytes:NULL length:0];
            _outputOffset = 0;
        }
        for (int i = 0; i < count; i++) {
            size_t length = packets[i].vm_pkt_size;
            if (length < 14 || length > _maxPacket || _output.length + length + 4 > kPendingLimit) continue;
            uint32_t header = htonl((uint32_t)length);
            [_output appendBytes:&header length:4];
            [_output appendBytes:vectors[i].iov_base length:length];
        }
        [self flushOutput];
        if (_closed || count < _readBatch) return;
    }
    __weak AsbNatPort *weakPort = self;
    dispatch_async(_queue, ^{ [weakPort readNetwork]; });
}

- (BOOL)writeFrame:(void *)bytes length:(size_t)length {
    if (length < 14 || length > _maxPacket) return YES;
    struct iovec vector = { bytes, length };
    struct vmpktdesc packet = { length, &vector, 1, 0 };
    int packets = 1;
    vmnet_return_t status = vmnet_write(_interface, &packet, &packets);
    if (status != VMNET_SUCCESS && status != VMNET_BUFFER_EXHAUSTED &&
        status != VMNET_PACKET_TOO_BIG && status != VMNET_INVALID_ARGUMENT) {
        NetworkLog([NSString stringWithFormat:@"[%@] NAT send failed: %u", _name, status]);
        [self fail:NetworkError(@"Write shared NAT interface", status)];
        return NO;
    }
    return YES;
}

- (void)readGuest {
    if (_closed) return;
    uint8_t buffer[kFrameLimit];
    for (int batch = 0; batch < 32; batch++) {
        struct iovec vector = { buffer, sizeof(buffer) };
        struct msghdr message = { .msg_iov = &vector, .msg_iovlen = 1 };
        ssize_t count = recvmsg(_fd, &message, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (count <= 0) { [self fail:NetworkError(@"Guest network socket disconnected", count < 0 ? errno : EPIPE)]; return; }
        if (_datagram) {
            if (message.msg_flags & MSG_TRUNC) {
                [self fail:NetworkError(@"Invalid guest network datagram", EMSGSIZE)]; return;
            }
            if (![self writeFrame:buffer length:(size_t)count]) return;
            continue;
        }
        [_input appendBytes:buffer length:(NSUInteger)count];
        NSUInteger offset = 0;
        while (_input.length - offset >= 4) {
            uint32_t header;
            memcpy(&header, (const char *)_input.bytes + offset, 4);
            size_t length = ntohl(header);
            if (length > kFrameLimit) { [self fail:NetworkError(@"Invalid guest network frame", EMSGSIZE)]; return; }
            if (_input.length - offset < length + 4) break;
            if (![self writeFrame:(char *)_input.mutableBytes + offset + 4 length:length]) return;
            offset += length + 4;
        }
        if (offset) [_input replaceBytesInRange:NSMakeRange(0, offset) withBytes:NULL length:0];
    }
}

- (BOOL)launchTask:(NSTask *)task error:(NSError **)error {
    __block BOOL launched = NO;
    __block NSError *launchError;
    dispatch_sync(_queue, ^{
        if (self->_closed || self->_starting || (!self->_interface && !self->_usesVhostUser) || !self->_childHandle) {
            launchError = NetworkError(@"Guest NAT interface is no longer ready", ENOTCONN);
            return;
        }
        task.standardInput = self->_childHandle;
        launched = [task launchAndReturnError:&launchError];
        [self->_childHandle closeFile]; self->_childHandle = nil;
    });
    if (!launched && error) *error = launchError;
    return launched;
}

- (void)fail:(NSError *)error {
    if (_closed) return;
    BOOL starting = _completion != nil;
    void (^failure)(NSError *) = self.onFailure;
    [self finish:error];
    [self stopOnQueue];
    if (!starting && failure) dispatch_async(dispatch_get_main_queue(), ^{ failure(error); });
}

- (void)releaseInterface {
    if (_interface && !_starting) {
        vmnet_interface_set_event_callback(_interface, VMNET_INTERFACE_PACKETS_AVAILABLE, NULL, NULL);
        NSString *name = _name;
        vmnet_return_t result = vmnet_stop_interface(_interface, _queue, ^(vmnet_return_t status) {
            if (status != VMNET_SUCCESS)
                NetworkLog([NSString stringWithFormat:@"[%@] NAT interface cleanup failed: %u", name, status]);
        });
        if (result != VMNET_SUCCESS)
            NetworkLog([NSString stringWithFormat:@"[%@] NAT interface cleanup was not scheduled: %u", name, result]);
        _interface = NULL;
        _owner = nil;
    }
}

- (void)stopOnQueue {
    if (_closed) return;
    _closed = YES;
    [self finish:NetworkError(@"Guest network startup cancelled", ECANCELED)];
    [_childHandle closeFile]; _childHandle = nil;
    [self stopWorker];
    if (_readSource) {
        if (!_writeResumed) dispatch_resume(_writeSource);
        dispatch_source_cancel(_writeSource);
        dispatch_source_cancel(_readSource);
        _readSource = nil; _writeSource = nil;
    } else if (_fd >= 0) {
        close(_fd);
    }
    _fd = -1;
    [self releaseInterface];
}
- (void)stop {
    if (!_queue) return;
    if (dispatch_get_specific(&kPortQueue) == (__bridge void *)self) [self stopOnQueue];
    else dispatch_sync_f(_queue, (__bridge void *)self, StopPort);
}
- (void)dealloc { [self stop]; }
@end
