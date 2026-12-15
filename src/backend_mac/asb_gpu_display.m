#import "asb_gpu_display.h"
#include "../../tools/transport/asb_gpu_display.h"
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <mach/mach_time.h>

@interface AsbGpuDisplayConnection : NSObject
- (instancetype)initWithFd:(int)fd;
- (BOOL)sendPacket:(AsbDirectFrame)packet;
- (void)acknowledge:(AsbDirectFrame)packet;
- (void)invalidate;
@property(nonatomic, readonly) int fd;
@end

@implementation AsbGpuDisplayConnection {
    NSLock *_lock;
    dispatch_queue_t _writer;
    BOOL _closed;
}
- (instancetype)initWithFd:(int)fd
{
    if (!(self = [super init]))
        return nil;
    _fd = fd;
    _lock = [NSLock new];
    _writer = dispatch_queue_create("com.appsandbox.gpu-display.acks", DISPATCH_QUEUE_SERIAL);
    return self;
}
- (BOOL)sendPacket:(AsbDirectFrame)packet
{
    [_lock lock];
    BOOL closed = _closed;
    [_lock unlock];
    if (closed)
        return NO;
    size_t offset = 0;
    while (offset < sizeof(packet)) {
        ssize_t sent = send(_fd, (const uint8_t *)&packet + offset, sizeof(packet) - offset, 0);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0) {
            [self invalidate];
            return NO;
        }
        offset += (size_t)sent;
    }
    return YES;
}
- (void)acknowledge:(AsbDirectFrame)packet
{
    packet.type = ASB_DIRECT_ACK;
    dispatch_async(_writer, ^{
      [self sendPacket:packet];
    });
}
- (void)invalidate
{
    [_lock lock];
    if (!_closed) {
        _closed = YES;
        shutdown(_fd, SHUT_RDWR);
    }
    [_lock unlock];
}
- (void)dealloc
{
    close(_fd);
}
@end

@interface AsbGpuDisplayFrame ()
- (instancetype)initWithPacket:(AsbDirectFrame)packet
                        buffer:(id<MTLBuffer>)buffer
                    connection:(AsbGpuDisplayConnection *)connection;
@end

@implementation AsbGpuDisplayFrame {
    AsbDirectFrame _packet;
    id<MTLBuffer> _buffer;
    AsbGpuDisplayConnection *_connection;
}
- (instancetype)initWithPacket:(AsbDirectFrame)packet
                        buffer:(id<MTLBuffer>)buffer
                    connection:(AsbGpuDisplayConnection *)connection
{
    if (!(self = [super init]))
        return nil;
    _packet = packet;
    _receivedTicks = mach_absolute_time();
    _buffer = buffer;
    _connection = connection;
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:packet.format == 10 ? MTLPixelFormatRGBA16Float :
                                         packet.format == 87 ? MTLPixelFormatBGRA8Unorm :
                                         packet.format == 24 ? MTLPixelFormatRGB10A2Unorm : MTLPixelFormatRGBA8Unorm
                                     width:packet.width
                                    height:packet.height
                                 mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    _texture = [buffer newTextureWithDescriptor:descriptor
                                         offset:(NSUInteger)packet.offset
                                    bytesPerRow:packet.rowPitch];
    if (!_texture)
        return nil;
    return self;
}
- (AsbDirectFrame)packet
{
    return _packet;
}
- (nullable const void *)completedPixels
{
    const unsigned char *source = _buffer.contents;
    uint64_t extent = (uint64_t)_packet.rowPitch * _packet.height;
    if (!source || _packet.offset > _buffer.length || extent > _buffer.length - _packet.offset)
        return NULL;
    return source + _packet.offset;
}
- (void)dealloc
{
    [_connection acknowledge:_packet];
}
@end

@implementation AsbGpuDisplay {
    NSString *_path;
    id<MTLDevice> _device;
    DisplayGpuPacket _source;
    uid_t _ownerUID;
    NSLock *_lock;
    BOOL _stopped, _started;
    AsbGpuDisplayConnection *_connection;
    AsbGpuDisplayFrame *_pending;
    dispatch_block_t _frameAvailable, _disconnected;
}
- (nullable instancetype)initWithSocketPath:(NSString *)path
                                     device:(id<MTLDevice>)device
                                     source:(DisplayGpuPacket)source
                                   ownerUID:(uid_t)ownerUID
                             frameAvailable:(dispatch_block_t)frameAvailable
                               disconnected:(dispatch_block_t)disconnected
{
    struct stat st;
    if (!source.process_id || path.length == 0 ||
        strlen(path.fileSystemRepresentation) >= sizeof(((struct sockaddr_un *)0)->sun_path) ||
        lstat(path.fileSystemRepresentation, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != ownerUID)
        return nil;
    if (!(self = [super init]))
        return nil;
    _path = [path copy];
    _device = device;
    _source = source;
    _ownerUID = ownerUID;
    _lock = [NSLock new];
    _frameAvailable = [frameAvailable copy];
    _disconnected = [disconnected copy];
    return self;
}
- (void)start
{
    [_lock lock];
    BOOL start = !_started && !_stopped;
    _started = YES;
    [_lock unlock];
    if (start)
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
          @autoreleasepool {
              [self receiveFrames];
          }
        });
}
- (void)invalidate
{
    [_lock lock];
    _stopped = YES;
    AsbGpuDisplayConnection *connection = _connection;
    AsbGpuDisplayFrame *pending = _pending;
    _pending = nil;
    [_lock unlock];
    [connection invalidate];
    (void)pending;
}
- (nullable AsbGpuDisplayFrame *)pendingFrame
{
    [_lock lock];
    AsbGpuDisplayFrame *frame = _pending;
    [_lock unlock];
    return frame;
}
- (nullable AsbGpuDisplayFrame *)takeFrame
{
    [_lock lock];
    AsbGpuDisplayFrame *frame = _pending;
    _pending = nil;
    [_lock unlock];
    return frame;
}
- (BOOL)readPacket:(AsbDirectFrame *)packet connection:(AsbGpuDisplayConnection *)connection
{
    size_t offset = 0;
    while (offset < sizeof(*packet)) {
        ssize_t got = recv(connection.fd, (uint8_t *)packet + offset, sizeof(*packet) - offset, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return NO;
        offset += (size_t)got;
    }
    return YES;
}
- (void)receiveFrames
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    AsbGpuDisplayConnection *connection =
        fd < 0 ? nil : [[AsbGpuDisplayConnection alloc] initWithFd:fd];
    [_lock lock];
    BOOL stopped = _stopped;
    _connection = connection;
    [_lock unlock];
    if (!stopped && connection) {
        int one = 1;
        struct timeval timeout = {1, 0};
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        struct sockaddr_un address = {0};
        address.sun_family = AF_UNIX;
        strlcpy(address.sun_path, _path.fileSystemRepresentation, sizeof(address.sun_path));
        uid_t peerUID = 0;
        gid_t peerGID = 0;
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0 &&
            getpeereid(fd, &peerUID, &peerGID) == 0 && peerUID == _ownerUID) {
            AsbDirectFrame hello = {0};
            hello.magic = ASB_DIRECT_DISPLAY_MAGIC;
            hello.type = ASB_DIRECT_HELLO;
            hello.sourcePid = _source.process_id;
            hello.width = _source.width;
            hello.height = _source.height;
            hello.format = _source.format;
            hello.sequence = ASB_DIRECT_SOURCE_EVENTS;
            hello.reserved = _source.reserved & DISPLAY_GPU_CAP_TEXTURE;
            if ([connection sendPacket:hello])
                [self receiveFromConnection:connection];
        }
    }
    [connection invalidate];
    [_lock lock];
    stopped = _stopped;
    _connection = nil;
    [_lock unlock];
    if (!stopped)
        _disconnected();
}
- (void)receiveFromConnection:(AsbGpuDisplayConnection *)connection
{
    uint64_t sequence = 0, generation = 0;
    id<MTLBuffer> buffers[ASB_DIRECT_SLOTS] = {};
    uint64_t offsets[ASB_DIRECT_SLOTS] = {};
    NSString *storagePath = nil;
    for (;;) {
        @autoreleasepool {
            AsbDirectFrame packet = {0};
            if (![self readPacket:&packet connection:connection])
                return;
            if (packet.magic == ASB_DIRECT_DISPLAY_MAGIC && packet.type == ASB_DIRECT_SOURCE_LOST &&
                !packet.reserved && packet.sourcePid == _source.process_id)
                return;
            uint64_t extent = (uint64_t)packet.rowPitch * packet.height;
            BOOL pooled = packet.reserved == DISPLAY_GPU_CAP_TEXTURE;
            if (pooled && (!(_source.reserved & DISPLAY_GPU_CAP_TEXTURE) ||
                (packet.offset & 65535) || packet.bytes != ((extent + 65535) & ~UINT64_C(65535)))) return;
            uint64_t fileOffset = pooled ? packet.offset : 0;
            if (pooled) packet.offset = 0;
            if (packet.magic != ASB_DIRECT_DISPLAY_MAGIC || packet.type != ASB_DIRECT_FRAME ||
                (packet.reserved && !pooled) || packet.sourcePid != _source.process_id ||
                packet.slot >= ASB_DIRECT_SLOTS || !packet.sequence ||
                packet.sequence <= sequence || !packet.generation ||
                packet.generation < generation || !packet.width || !packet.height ||
                packet.width > 8192 || packet.height > 8192 ||
                !asb_direct_format_bytes(packet.format) ||
                packet.rowPitch < packet.width * asb_direct_format_bytes(packet.format) || packet.rowPitch % 256 ||
                !memchr(packet.path, 0, sizeof(packet.path)) || packet.offset > packet.bytes ||
                extent > packet.bytes - packet.offset ||
                packet.bytes > ASB_DIRECT_MAX_STORAGE_BYTES)
                return;
            sequence = packet.sequence;
            if (packet.width != _source.width || packet.height != _source.height || packet.format != _source.format) {
                [connection acknowledge:packet];
                continue;
            }
            NSString *path = [NSString stringWithUTF8String:packet.path];
            if (!path.isAbsolutePath ||
                ![path.stringByDeletingLastPathComponent
                    isEqualToString:_path.stringByDeletingLastPathComponent])
                return;
            if (pooled && ![path.lastPathComponent isEqualToString:@"gpupv-primary-surfaces.bin"]) return;
            if (packet.generation != generation) {
                for (unsigned i = 0; i < ASB_DIRECT_SLOTS; ++i) buffers[i] = nil;
                storagePath = path;
            } else if (![storagePath isEqualToString:path]) return;
            unsigned index = pooled ? packet.slot : 0;
            id<MTLBuffer> storage = buffers[index];
            if (!storage || offsets[index] != fileOffset) {
                int fd = open(packet.path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
                struct stat st = {0};
                void *mapping = MAP_FAILED;
                if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == _ownerUID &&
                    st.st_size > 0 && fileOffset <= (uint64_t)st.st_size &&
                    (pooled ? packet.bytes <= (uint64_t)st.st_size - fileOffset : (uint64_t)st.st_size == packet.bytes))
                    mapping = mmap(NULL, (size_t)packet.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)fileOffset);
                if (fd >= 0)
                    close(fd);
                if (mapping == MAP_FAILED)
                    return;
                storage = [_device newBufferWithBytesNoCopy:mapping
                                                     length:(NSUInteger)packet.bytes
                                                    options:MTLResourceStorageModeShared
                                                deallocator:^(void *bytes, NSUInteger length) {
                                                  munmap(bytes, length);
                                                }];
                if (!storage) {
                    munmap(mapping, (size_t)packet.bytes);
                    return;
                }
                buffers[index] = storage;
                offsets[index] = fileOffset;
            } else if (storage.length != packet.bytes)
                return;
            generation = packet.generation;
            AsbGpuDisplayFrame *frame = [[AsbGpuDisplayFrame alloc] initWithPacket:packet
                                                                            buffer:storage
                                                                        connection:connection];
            if (!frame)
                return;
            [_lock lock];
            BOOL stopped = _stopped;
            AsbGpuDisplayFrame *previous = _pending;
            if (!stopped)
                _pending = frame;
            [_lock unlock];
            (void)previous;
            if (stopped)
                return;
            _frameAvailable();
        }
    }
}
@end
