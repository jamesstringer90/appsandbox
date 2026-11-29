#import <Foundation/Foundation.h>
#import <vmnet/vmnet.h>
#include <xpc/xpc.h>
#include <libkern/OSByteOrder.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/socket.h>
#include <grp.h>
#include <arpa/inet.h>
#include "qemu/compiler.h"
#include "standard-headers/linux/virtio_net.h"
#include "standard-headers/linux/virtio_config.h"
#include "libvhost-user.h"

enum { Batch = 32, FrameLimit = 65536, SerializationLimit = 65536 };

static BOOL runAsOwner(uid_t uid, gid_t gid);

@class VmnetPort;
typedef struct {
    VuDev dev;
    __unsafe_unretained VmnetPort *port;
} Backend;

@interface VmnetPort : NSObject {
@public
    Backend backend;
    BOOL mergeable;
    size_t headerLength;
}
- (void)start:(xpc_object_t)network ownerUID:(uid_t)uid ownerGID:(gid_t)gid;
- (void)fail:(const char *)reason;
- (void)watch:(int)fd callback:(vu_watch_cb)callback opaque:(void *)opaque;
- (void)unwatch:(int)fd;
@end

static VmnetPort *portForDevice(VuDev *dev)
{
    return ((Backend *)dev)->port;
}

static void panicBackend(VuDev *dev, const char *reason)
{
    [portForDevice(dev) fail:reason];
}

static void setWatch(VuDev *dev, int fd, int events, vu_watch_cb callback,
                     void *opaque)
{
    if (events != VU_WATCH_IN) {
        [portForDevice(dev) fail:"Unsupported notifier events"];
        return;
    }
    [portForDevice(dev) watch:fd callback:callback opaque:opaque];
}

static void removeWatch(VuDev *dev, int fd)
{
    [portForDevice(dev) unwatch:fd];
}

static uint64_t getFeatures(VuDev *dev)
{
    return UINT64_C(1) << VIRTIO_NET_F_MRG_RXBUF;
}

static void setFeatures(VuDev *dev, uint64_t features)
{
    VmnetPort *port = portForDevice(dev);
    port->mergeable = (features >> VIRTIO_NET_F_MRG_RXBUF) & 1;
    port->headerLength = port->mergeable || ((features >> VIRTIO_F_VERSION_1) & 1)
        ? sizeof(struct virtio_net_hdr_mrg_rxbuf) : sizeof(struct virtio_net_hdr);
}

static void queueKick(VuDev *dev, int index)
{
}

static void queueStarted(VuDev *dev, int index, bool started)
{
    vu_set_queue_handler(dev, vu_get_queue(dev, index), started ? queueKick : NULL);
}

static const VuDevIface backendInterface = {
    .get_features = getFeatures,
    .set_features = setFeatures,
    .queue_set_started = queueStarted,
};

static size_t iovLength(const struct iovec *iov, unsigned count)
{
    size_t length = 0;
    for (unsigned i = 0; i < count; i++) {
        if (iov[i].iov_len > SIZE_MAX - length) {
            return SIZE_MAX;
        }
        length += iov[i].iov_len;
    }
    return length;
}

static void writeIov(const struct iovec *iov, unsigned count, size_t skip,
                     const void *bytes, size_t length)
{
    const uint8_t *src = bytes;
    for (unsigned i = 0; i < count && length; i++) {
        if (skip >= iov[i].iov_len) {
            skip -= iov[i].iov_len;
            continue;
        }
        size_t n = MIN(length, iov[i].iov_len - skip);
        memcpy((uint8_t *)iov[i].iov_base + skip, src, n);
        src += n;
        length -= n;
        skip = 0;
    }
}

static BOOL queueReady(VuDev *dev, VuVirtq *queue)
{
    return vu_queue_started(dev, queue) && vu_queue_enabled(dev, queue) &&
           queue->kick_fd >= 0 && queue->call_fd >= 0 &&
           queue->vring.desc && queue->vring.avail && queue->vring.used;
}

@implementation VmnetPort {
    dispatch_queue_t _queue;
    NSMutableDictionary<NSNumber *, dispatch_source_t> *_watches;
    dispatch_source_t _controlSource;
    vmnet_network_ref _network;
    interface_ref _interface;
    int _control;
    BOOL _started, _starting, _closed, _failed, _scheduled;
    size_t _maxPacket;
    int _readBatch, _writeBatch, _rxIndex, _rxCount;
    NSMutableData *_rxStorage, *_txStorage;
    struct vmpktdesc _rxPackets[Batch];
    struct iovec _rxVectors[Batch];
}

- (instancetype)init
{
    if ((self = [super init])) {
        _queue = dispatch_queue_create("app.appsandbox.vhost-vmnet", DISPATCH_QUEUE_SERIAL);
        _watches = [NSMutableDictionary dictionary];
        _control = STDIN_FILENO;
        backend.port = self;
    }
    return self;
}

- (void)fail:(const char *)reason
{
    if (!_failed) {
        NSLog(@"Network worker: %s", reason);
        _failed = YES;
    }
}

- (BOOL)reply:(uint32_t)status
{
    if (status) NSLog(@"Network worker: startup failed: %u", status);
    uint32_t wire = htonl(status);
    ssize_t written;
    do { written = send(_control, &wire, sizeof(wire), 0); } while (written < 0 && errno == EINTR);
    return written == sizeof(wire);
}

- (void)start:(xpc_object_t)serialized ownerUID:(uid_t)uid ownerGID:(gid_t)gid
{
    dispatch_async(_queue, ^{
        vmnet_return_t status = VMNET_FAILURE;
        self->_network = vmnet_network_create_with_serialization(serialized, &status);
        if (!self->_network) {
            [self reply:status];
            [self stopOnQueue];
            return;
        }
        xpc_object_t desc = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_bool(desc, vmnet_allocate_mac_address_key, false);
        xpc_dictionary_set_bool(desc, vmnet_enable_isolation_key, false);
        self->_starting = YES;
        self->_interface = vmnet_interface_start_with_network(self->_network, desc, self->_queue,
            ^(vmnet_return_t result, xpc_object_t parameters) {
                self->_starting = NO;
                if (self->_closed) { [self releaseInterface]; return; }
                uint32_t error = result == VMNET_SUCCESS ? 0 : result;
                if (!error && !runAsOwner(uid, gid)) error = EPERM;
                if (!error) {
                    self->_maxPacket = xpc_dictionary_get_uint64(parameters, vmnet_max_packet_size_key);
                    uint64_t readLimit = xpc_dictionary_get_uint64(parameters, vmnet_read_max_packets_key);
                    uint64_t writeLimit = xpc_dictionary_get_uint64(parameters, vmnet_write_max_packets_key);
                    self->_readBatch = (int)MIN((uint64_t)Batch, readLimit ? readLimit : 1);
                    self->_writeBatch = (int)MIN((uint64_t)Batch, writeLimit ? writeLimit : 1);
                    if (self->_maxPacket < 14 || self->_maxPacket > FrameLimit) {
                        error = VMNET_FAILURE;
                    } else {
                        self->_rxStorage = [NSMutableData dataWithLength:self->_maxPacket * self->_readBatch];
                        self->_txStorage = [NSMutableData dataWithLength:self->_maxPacket * self->_writeBatch];
                        if (![self installBackend]) error = VMNET_FAILURE;
                    }
                }
                BOOL replied = [self reply:error];
                if (error || !replied) {
                    self->_failed = YES;
                    [self stopOnQueue];
                }
            });
        if (!self->_interface) {
            self->_starting = NO;
            [self reply:VMNET_FAILURE];
            [self stopOnQueue];
        }
    });
}

- (BOOL)installBackend
{
    if (!vu_init(&backend.dev, 2, _control, panicBackend, NULL, setWatch,
                 removeWatch, &backendInterface)) {
        return NO;
    }
    _started = YES;
    int readFd = dup(_control);
    if (readFd < 0) return NO;
    _controlSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, readFd, 0, _queue);
    if (!_controlSource) { close(readFd); return NO; }
    __weak VmnetPort *weakPort = self;
    dispatch_source_set_event_handler(_controlSource, ^{
        VmnetPort *port = weakPort;
        if (!port || port->_closed) return;
        if (!vu_dispatch(&port->backend.dev)) {
            [port stopOnQueue];
            return;
        }
        [port pump];
    });
    dispatch_source_set_cancel_handler(_controlSource, ^{ close(readFd); });
    dispatch_resume(_controlSource);
    return vmnet_interface_set_event_callback(_interface, VMNET_INTERFACE_PACKETS_AVAILABLE,
        _queue, ^(interface_event_t events, xpc_object_t event) { [weakPort pump]; }) == VMNET_SUCCESS;
}

- (void)watch:(int)fd callback:(vu_watch_cb)callback opaque:(void *)opaque
{
    [self unwatch:fd];
    int watchFd = dup(fd);
    if (watchFd < 0) { [self fail:"Duplicate notifier"]; return; }
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, watchFd, 0, _queue);
    if (!source) { close(watchFd); [self fail:"Create notifier source"]; return; }
    _watches[@(fd)] = source;
    __weak VmnetPort *weakPort = self;
    __weak dispatch_source_t weakSource = source;
    dispatch_source_set_event_handler(source, ^{
        VmnetPort *port = weakPort;
        if (!port || port->_closed || port->_watches[@(fd)] != weakSource) return;
        callback(&port->backend.dev, VU_WATCH_IN, opaque);
        [port pump];
    });
    dispatch_source_set_cancel_handler(source, ^{ close(watchFd); });
    dispatch_resume(source);
}

- (void)unwatch:(int)fd
{
    dispatch_source_t source = _watches[@(fd)];
    if (source) {
        [_watches removeObjectForKey:@(fd)];
        dispatch_source_cancel(source);
    }
}

- (BOOL)transmit
{
    VuDev *dev = &backend.dev;
    VuVirtq *queue = vu_get_queue(dev, 1);
    if (!queueReady(dev, queue) || vu_queue_empty(dev, queue)) return NO;
    VuVirtqElement *elements[Batch];
    struct vmpktdesc packets[Batch];
    struct iovec vectors[Batch];
    int count = 0, packetCount = 0;
    vu_queue_set_notification(dev, queue, 0);
    while (count < _writeBatch && count < queue->vring.num && !_failed) {
        VuVirtqElement *element = vu_queue_pop(dev, queue, sizeof(*element));
        if (!element) break;
        elements[count++] = element;
        size_t length = iovLength(element->out_sg, element->out_num);
        if (length < headerLength + 14 || length - headerLength > _maxPacket) continue;
        struct iovec *iov = element->out_sg;
        unsigned nvec = element->out_num;
        size_t skip = headerLength;
        while (nvec && skip >= iov->iov_len) { skip -= iov->iov_len; iov++; nvec--; }
        if (!nvec) continue;
        length -= headerLength;
        if (nvec == 1) {
            vectors[packetCount] = (struct iovec){(char *)iov->iov_base + skip, length};
        } else {
            char *buffer = (char *)_txStorage.mutableBytes + packetCount * _maxPacket;
            size_t offset = 0;
            for (unsigned i = 0; i < nvec; i++) {
                size_t n = iov[i].iov_len - skip;
                memcpy(buffer + offset, (char *)iov[i].iov_base + skip, n);
                offset += n;
                skip = 0;
            }
            vectors[packetCount] = (struct iovec){buffer, length};
        }
        packets[packetCount] = (struct vmpktdesc){length, &vectors[packetCount], 1, 0};
        packetCount++;
    }
    if (packetCount && !_failed) {
        vmnet_return_t status = vmnet_write(_interface, packets, &packetCount);
        if (status != VMNET_SUCCESS && status != VMNET_BUFFER_EXHAUSTED &&
            status != VMNET_PACKET_TOO_BIG && status != VMNET_INVALID_ARGUMENT) {
            [self fail:"Write vmnet interface"];
        }
    }
    for (int i = 0; i < count; i++) {
        vu_queue_fill(dev, queue, elements[i], 0, i);
        free(elements[i]);
    }
    if (count) {
        vu_queue_flush(dev, queue, count);
        vu_queue_notify(dev, queue);
    }
    vu_queue_set_notification(dev, queue, 1);
    return !_failed && !vu_queue_empty(dev, queue);
}

- (BOOL)deliver:(const void *)packet length:(size_t)length used:(unsigned *)used
{
    VuDev *dev = &backend.dev;
    VuVirtq *queue = vu_get_queue(dev, 0);
    VuVirtqElement *elements[VIRTQUEUE_MAX_SIZE];
    size_t capacities[VIRTQUEUE_MAX_SIZE];
    size_t total = 0, required = length + headerLength;
    unsigned count = 0;
    while (total < required && count < VIRTQUEUE_MAX_SIZE &&
           count < queue->vring.num - *used && !_failed) {
        VuVirtqElement *element = vu_queue_pop(dev, queue, sizeof(*element));
        if (!element) break;
        size_t capacity = iovLength(element->in_sg, element->in_num);
        elements[count] = element;
        capacities[count++] = capacity;
        if (!capacity || capacity > SIZE_MAX - total) {
            [self fail:"Invalid receive element size"];
            break;
        }
        total += capacity;
        if (!mergeable) break;
    }
    if (total < required || _failed || (count && capacities[0] < headerLength)) {
        if (count) vu_queue_rewind(dev, queue, count);
        for (unsigned i = 0; i < count; i++) free(elements[i]);
        if (count && (!mergeable || capacities[0] < headerLength)) [self fail:"Receive buffer too small"];
        return NO;
    }
    struct virtio_net_hdr_mrg_rxbuf header = {0};
    if (mergeable) header.num_buffers = OSSwapHostToLittleInt16(count);
    writeIov(elements[0]->in_sg, elements[0]->in_num, 0, &header, headerLength);
    size_t offset = 0;
    for (unsigned i = 0; i < count; i++) {
        size_t skip = i == 0 ? headerLength : 0;
        size_t n = MIN(capacities[i] - skip, length - offset);
        writeIov(elements[i]->in_sg, elements[i]->in_num, skip, (const char *)packet + offset, n);
        offset += n;
        vu_queue_fill(dev, queue, elements[i], (unsigned)(n + skip), (*used)++);
        free(elements[i]);
    }
    return YES;
}

- (BOOL)receive
{
    VuDev *dev = &backend.dev;
    VuVirtq *queue = vu_get_queue(dev, 0);
    if (!queueReady(dev, queue) || vu_queue_empty(dev, queue)) return NO;
    if (_rxIndex == _rxCount) {
        for (int i = 0; i < _readBatch; i++) {
            _rxVectors[i] = (struct iovec){(char *)_rxStorage.mutableBytes + i * _maxPacket, _maxPacket};
            _rxPackets[i] = (struct vmpktdesc){_maxPacket, &_rxVectors[i], 1, 0};
        }
        _rxIndex = 0;
        _rxCount = _readBatch;
        if (vmnet_read(_interface, _rxPackets, &_rxCount) != VMNET_SUCCESS ||
            _rxCount < 0 || _rxCount > _readBatch) {
            [self fail:"Read vmnet interface"];
            return NO;
        }
        if (!_rxCount) return NO;
    }
    unsigned used = 0;
    BOOL blocked = NO;
    vu_queue_set_notification(dev, queue, 0);
    while (_rxIndex < _rxCount && used < queue->vring.num && !_failed) {
        size_t length = _rxPackets[_rxIndex].vm_pkt_size;
        if (length >= 14 && length <= _maxPacket &&
            ![self deliver:_rxVectors[_rxIndex].iov_base length:length used:&used]) {
            blocked = YES;
            break;
        }
        _rxIndex++;
    }
    if (used) {
        vu_queue_flush(dev, queue, used);
        vu_queue_notify(dev, queue);
    }
    vu_queue_set_notification(dev, queue, 1);
    if (_failed) return NO;
    if (blocked) {
        return vu_queue_avail_bytes(dev, queue, (unsigned)(_rxPackets[_rxIndex].vm_pkt_size + headerLength), 0);
    }
    return !vu_queue_empty(dev, queue);
}

- (void)pump
{
    if (_closed || !_started) return;
    BOOL moreTX = !_failed && [self transmit];
    BOOL moreRX = !_failed && [self receive];
    if (_failed) { [self stopOnQueue]; return; }
    if ((moreTX || moreRX) && !_scheduled) {
        _scheduled = YES;
        dispatch_async(_queue, ^{
            self->_scheduled = NO;
            [self pump];
        });
    }
}

- (void)releaseInterface
{
    if (_starting) return;
    if (_interface) {
        vmnet_interface_set_event_callback(_interface, VMNET_INTERFACE_PACKETS_AVAILABLE, NULL, NULL);
        vmnet_return_t result = vmnet_stop_interface(_interface, _queue, ^(vmnet_return_t status) {
            if (status != VMNET_SUCCESS) NSLog(@"Network worker: vmnet cleanup failed: %u", status);
            if (self->_network) { CFRelease(self->_network); self->_network = NULL; }
            exit(self->_failed ? 1 : 0);
        });
        _interface = NULL;
        if (result == VMNET_SUCCESS) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), _queue, ^{ exit(self->_failed ? 1 : 0); });
            return;
        }
        NSLog(@"Network worker: vmnet cleanup not scheduled: %u", result);
    }
    if (_network) { CFRelease(_network); _network = NULL; }
    exit(_failed ? 1 : 0);
}

- (void)stopOnQueue
{
    if (_closed) return;
    _closed = YES;
    if (_controlSource) {
        dispatch_source_cancel(_controlSource);
        _controlSource = nil;
    }
    if (_started) {
        vu_deinit(&backend.dev);
        _started = NO;
    } else if (_control >= 0) {
        close(_control);
    }
    _control = -1;
    [self releaseInterface];
}

@end

static BOOL runAsOwner(uid_t uid, gid_t gid)
{
    if (!uid) return NO;
    if (geteuid() == 0) {
        if (setgroups(1, &gid) || setgid(gid) || setuid(uid)) return NO;
    }
    if (getuid() != uid || geteuid() != uid || getgid() != gid || getegid() != gid) return NO;
    return setuid(0) == -1;
}

static BOOL readExact(int fd, void *buffer, size_t length)
{
    uint8_t *bytes = buffer;
    while (length) {
        ssize_t n = recv(fd, bytes, length, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return NO;
        bytes += n;
        length -= n;
    }
    return YES;
}

static xpc_object_t readNetwork(void)
{
    uint32_t wire;
    if (!readExact(STDIN_FILENO, &wire, sizeof(wire))) return NULL;
    size_t length = ntohl(wire);
    if (!length || length > SerializationLimit) return NULL;
    NSMutableData *data = [NSMutableData dataWithLength:length];
    if (!readExact(STDIN_FILENO, data.mutableBytes, length)) return NULL;
    id object = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:NULL error:NULL];
    if (![object isKindOfClass:NSDictionary.class] || ![object count]) return NULL;
    xpc_object_t network = xpc_dictionary_create(NULL, NULL, 0);
    for (id key in object) {
        if (![key isKindOfClass:NSString.class] || ![object[key] isKindOfClass:NSData.class]) return NULL;
        NSData *value = object[key];
        xpc_dictionary_set_data(network, [key UTF8String], value.bytes, value.length);
    }
    return network;
}

static VmnetPort *port;

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc != 3 || geteuid() != 0) return 2;
        char *end;
        unsigned long uid = strtoul(argv[1], &end, 10);
        if (*end || !uid || uid > UINT32_MAX) return 2;
        unsigned long gid = strtoul(argv[2], &end, 10);
        if (*end || gid > UINT32_MAX) return 2;
        signal(SIGPIPE, SIG_IGN);
        int flags = fcntl(STDIN_FILENO, F_GETFL);
        int one = 1;
        if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags & ~O_NONBLOCK) < 0 ||
            setsockopt(STDIN_FILENO, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) return 2;
        xpc_object_t network = readNetwork();
        if (!network) return 2;
        port = [VmnetPort new];
        [port start:network ownerUID:(uid_t)uid ownerGID:(gid_t)gid];
        dispatch_main();
    }
}
