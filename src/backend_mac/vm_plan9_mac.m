#import "vm_plan9_mac.h"
#import "asb_ivshmem_transport.h"
#include "../../tools/transport/asb_transport.h"
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    P9_MSIZE = 65536,
    P9_MAX_FIDS = 4096,
    P9_MAX_NODES = 4096,
    P9_MAX_DEPTH = 64,
    P9_RLERROR = 7,
    P9_TLOPEN = 12,
    P9_RLOPEN = 13,
    P9_TGETATTR = 24,
    P9_RGETATTR = 25,
    P9_TREADDIR = 40,
    P9_RREADDIR = 41,
    P9_TVERSION = 100,
    P9_RVERSION = 101,
    P9_TATTACH = 104,
    P9_RATTACH = 105,
    P9_TWALK = 110,
    P9_RWALK = 111,
    P9_TREAD = 116,
    P9_RREAD = 117,
    P9_TCLUNK = 120,
    P9_RCLUNK = 121
};

typedef struct {
    const uint8_t *bytes;
    size_t length;
    size_t position;
    BOOL valid;
} P9Reader;

typedef struct {
    uint8_t *bytes;
    size_t capacity;
    size_t length;
    BOOL valid;
} P9Writer;

static uint64_t p9_read_integer(P9Reader *reader, size_t size)
{
    if (!reader->valid || size > reader->length - reader->position) {
        reader->valid = NO;
        return 0;
    }
    uint64_t result = 0;
    for (size_t i = 0; i < size; i++) result |= (uint64_t)reader->bytes[reader->position++] << (8 * i);
    return result;
}

static NSString *p9_read_string(P9Reader *reader)
{
    size_t length = (size_t)p9_read_integer(reader, 2);
    if (!reader->valid || length > reader->length - reader->position) {
        reader->valid = NO;
        return nil;
    }
    const uint8_t *bytes = reader->bytes + reader->position;
    reader->position += length;
    if (memchr(bytes, 0, length)) {
        reader->valid = NO;
        return nil;
    }
    NSString *result = [[NSString alloc] initWithBytes:bytes length:length encoding:NSUTF8StringEncoding];
    if (!result) reader->valid = NO;
    return result;
}

static void p9_write_integer(P9Writer *writer, uint64_t value, size_t size)
{
    if (!writer->valid || size > writer->capacity - writer->length) {
        writer->valid = NO;
        return;
    }
    for (size_t i = 0; i < size; i++) writer->bytes[writer->length++] = (uint8_t)(value >> (8 * i));
}

static void p9_write_bytes(P9Writer *writer, const void *bytes, size_t length)
{
    if (!writer->valid || length > writer->capacity - writer->length) {
        writer->valid = NO;
        return;
    }
    if (length) memcpy(writer->bytes + writer->length, bytes, length);
    writer->length += length;
}

static void p9_write_string(P9Writer *writer, NSString *string)
{
    NSData *data = [string dataUsingEncoding:NSUTF8StringEncoding];
    if (!data || data.length > UINT16_MAX) {
        writer->valid = NO;
        return;
    }
    p9_write_integer(writer, data.length, 2);
    p9_write_bytes(writer, data.bytes, data.length);
}

static BOOL p9_valid_name(NSString *name)
{
    NSData *bytes = [name dataUsingEncoding:NSUTF8StringEncoding];
    return bytes && bytes.length > 0 && bytes.length <= UINT16_MAX &&
        !memchr(bytes.bytes, 0, bytes.length) &&
        [name rangeOfString:@"/"].location == NSNotFound &&
        [name rangeOfString:@"\\"].location == NSNotFound &&
        ![name isEqualToString:@"."] && ![name isEqualToString:@".."];
}

static uint32_t p9_linux_error(int error)
{
    switch (error) {
        case EPERM: return 1;
        case ENOENT: return 2;
        case EINTR: return 4;
        case EIO: return 5;
        case EBADF: return 9;
        case EAGAIN: return 11;
        case ENOMEM: return 12;
        case EACCES: return 13;
        case EFAULT: return 14;
        case EBUSY: return 16;
        case EEXIST: return 17;
        case EXDEV: return 18;
        case ENODEV: return 19;
        case ENOTDIR: return 20;
        case EISDIR: return 21;
        case EINVAL: return 22;
        case ENFILE: return 23;
        case EMFILE: return 24;
        case EFBIG: return 27;
        case ENOSPC: return 28;
        case EROFS: return 30;
        case EMLINK: return 31;
        case EPIPE: return 32;
        case ERANGE: return 34;
        case ENAMETOOLONG: return 36;
        case ENOSYS: return 38;
        case ENOTEMPTY: return 39;
        case ELOOP: return 40;
        case EOVERFLOW: return 75;
        case ENOTSUP: return 95;
#if EOPNOTSUPP != ENOTSUP
        case EOPNOTSUPP: return 95;
#endif
        case ETIMEDOUT: return 110;
        case ESTALE: return 116;
        default: return 5;
    }
}

static BOOL p9_same_file(const struct stat *left, const struct stat *right, BOOL allowUnlink)
{
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino &&
        left->st_mode == right->st_mode && left->st_size == right->st_size &&
        left->st_mtimespec.tv_sec == right->st_mtimespec.tv_sec &&
        left->st_mtimespec.tv_nsec == right->st_mtimespec.tv_nsec &&
        ((left->st_nlink == right->st_nlink &&
          left->st_ctimespec.tv_sec == right->st_ctimespec.tv_sec &&
          left->st_ctimespec.tv_nsec == right->st_ctimespec.tv_nsec) ||
         (allowUnlink && S_ISREG(left->st_mode) && right->st_nlink < left->st_nlink));
}

@interface P9Node : NSObject {
@public
    int fd;
    struct stat metadata;
    struct stat verifiedMetadata;
    pthread_mutex_t verificationLock;
    uint64_t identity;
}
@property (nonatomic, copy) NSDictionary<NSString *, P9Node *> *children;
@property (nonatomic, copy) NSArray<NSString *> *names;
@property (nonatomic, weak) P9Node *parent;
@property (nonatomic, copy) NSString *expectedHash;
@end

@implementation P9Node
- (instancetype)init
{
    if ((self = [super init])) {
        fd = -1;
        pthread_mutex_init(&verificationLock, NULL);
    }
    return self;
}
- (void)dealloc
{
    if (fd >= 0) close(fd);
    pthread_mutex_destroy(&verificationLock);
}
@end

@interface P9Fid : NSObject
@property (nonatomic, strong) P9Node *node;
@property (nonatomic, assign) BOOL opened;
@end
@implementation P9Fid
@end

static void p9_write_qid(P9Writer *writer, P9Node *node)
{
    uint64_t version = (uint64_t)node->metadata.st_mtimespec.tv_sec ^
        (uint64_t)node->metadata.st_mtimespec.tv_nsec ^ (uint64_t)node->metadata.st_size;
    p9_write_integer(writer, S_ISDIR(node->metadata.st_mode) ? 0x80 : 0, 1);
    p9_write_integer(writer, (uint32_t)version, 4);
    p9_write_integer(writer, node->identity, 8);
}

static BOOL p9_receive(int fd, void *bytes, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t count = recv(fd, (uint8_t *)bytes + done, length - done, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return NO;
        done += (size_t)count;
    }
    return YES;
}

static BOOL p9_send(int fd, const void *bytes, size_t length)
{
    size_t done = 0;
    while (done < length) {
        ssize_t count = send(fd, (const uint8_t *)bytes + done, length - done, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return NO;
        done += (size_t)count;
    }
    return YES;
}

static BOOL p9_hash_matches(P9Node *node, NSString *expected)
{
    if (expected.length != CC_SHA256_DIGEST_LENGTH * 2) {
        errno = EINVAL;
        return NO;
    }
    uint8_t expectedBytes[CC_SHA256_DIGEST_LENGTH];
    for (NSUInteger i = 0; i < sizeof(expectedBytes); i++) {
        unsigned int value = 0;
        for (NSUInteger digit = 0; digit < 2; digit++) {
            unichar character = [expected characterAtIndex:i * 2 + digit];
            if (character >= '0' && character <= '9') value = value * 16 + character - '0';
            else if (character >= 'a' && character <= 'f') value = value * 16 + character - 'a' + 10;
            else if (character >= 'A' && character <= 'F') value = value * 16 + character - 'A' + 10;
            else { errno = EINVAL; return NO; }
        }
        expectedBytes[i] = (uint8_t)value;
    }
    uint8_t bytes[P9_MSIZE];
    uint8_t actual[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    off_t offset = 0;
    while (offset < node->metadata.st_size) {
        size_t wanted = (size_t)MIN((off_t)sizeof(bytes), node->metadata.st_size - offset);
        ssize_t count = pread(node->fd, bytes, wanted, offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { if (!count) errno = EIO; return NO; }
        CC_SHA256_Update(&context, bytes, (CC_LONG)count);
        offset += count;
    }
    CC_SHA256_Final(actual, &context);
    if (memcmp(expectedBytes, actual, sizeof(actual))) { errno = ESTALE; return NO; }
    return YES;
}

static ssize_t p9_read_node(P9Node *node, void *bytes, size_t count, off_t offset)
{
    pthread_mutex_lock(&node->verificationLock);
    int failure = 0;
    ssize_t actual = -1;
    struct stat before, after;
    for (unsigned int attempt = 0; attempt < 2; attempt++) {
        if (fstat(node->fd, &before) < 0) { failure = errno; break; }
        if (!p9_same_file(&node->verifiedMetadata, &before, NO)) {
            if (!p9_same_file(&node->verifiedMetadata, &before, YES) || !node.expectedHash) {
                failure = ESTALE;
                break;
            }
            if (!p9_hash_matches(node, node.expectedHash)) { failure = errno; break; }
            if (fstat(node->fd, &after) < 0) { failure = errno; break; }
            if (!p9_same_file(&before, &after, NO)) { failure = ESTALE; break; }
            node->verifiedMetadata = after;
        }
        do { actual = pread(node->fd, bytes, count, offset); }
        while (actual < 0 && errno == EINTR);
        if (actual < 0) { failure = errno; break; }
        if (fstat(node->fd, &after) < 0) { failure = errno; break; }
        if (!p9_same_file(&node->verifiedMetadata, &after, NO)) {
            if (!attempt && node.expectedHash && p9_same_file(&node->verifiedMetadata, &after, YES)) continue;
            failure = ESTALE;
            break;
        }
        break;
    }
    pthread_mutex_unlock(&node->verificationLock);
    if (failure) { errno = failure; return -1; }
    return actual;
}

@interface VmPlan9Mac () {
    pthread_mutex_t _lock;
    BOOL _running;
    BOOL _stopping;
    NSMutableSet<NSNumber *> *_connections;
    NSDictionary<NSString *, P9Node *> *_roots;
    dispatch_queue_t _queue;
    dispatch_group_t _workers;
    dispatch_semaphore_t _wake;
}
@property (nonatomic, strong) AsbIvshmemTransport *transport;
@property (nonatomic, copy) NSDictionary<NSString *, NSString *> *shares;
@end

@implementation VmPlan9Mac

- (instancetype)initWithTransport:(AsbIvshmemTransport *)transport
                          shares:(NSDictionary<NSString *, NSString *> *)shares
{
    if ((self = [super init])) {
        _transport = transport;
        _shares = [shares copy];
        _connections = [NSMutableSet set];
        _queue = dispatch_queue_create("com.appsandbox.plan9", DISPATCH_QUEUE_CONCURRENT);
        _workers = dispatch_group_create();
        _wake = dispatch_semaphore_create(0);
        pthread_mutex_init(&_lock, NULL);
    }
    return self;
}

- (void)dealloc
{
    [self stop];
    pthread_mutex_destroy(&_lock);
}

- (P9Node *)snapshotFD:(int)fd
                 path:(NSString *)path
               hashes:(NSDictionary<NSString *, NSString *> *)hashes
             included:(NSSet<NSString *> *)included
                depth:(NSUInteger)depth
                nodes:(NSUInteger *)nodes
           identities:(NSMutableDictionary<NSString *, NSNumber *> *)identities
{
    P9Node *node = [P9Node new];
    node->fd = fd;
    if (depth > P9_MAX_DEPTH || ++*nodes > P9_MAX_NODES) { errno = EOVERFLOW; return nil; }
    if (fstat(fd, &node->metadata) < 0) return nil;
    if (!S_ISREG(node->metadata.st_mode) && !S_ISDIR(node->metadata.st_mode)) {
        errno = EACCES;
        return nil;
    }
    NSString *key = [NSString stringWithFormat:@"%llu:%llu",
        (unsigned long long)node->metadata.st_dev, (unsigned long long)node->metadata.st_ino];
    NSNumber *identity = identities[key];
    if (!identity) identities[key] = identity = @(identities.count + 1);
    node->identity = identity.unsignedLongLongValue;
    if (S_ISREG(node->metadata.st_mode)) {
        if (hashes && !hashes[path]) { errno = EINVAL; return nil; }
        if (hashes && !p9_hash_matches(node, hashes[path])) return nil;
        node.expectedHash = hashes[path];
    } else {
        int listingFD = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (listingFD < 0) return nil;
        DIR *directory = fdopendir(listingFD);
        if (!directory) { int saved = errno; close(listingFD); errno = saved; return nil; }
        NSMutableDictionary<NSString *, P9Node *> *children = [NSMutableDictionary dictionary];
        int failure = 0;
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(directory);
            if (!entry) { failure = errno; break; }
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            NSString *name = [[NSString alloc] initWithBytes:entry->d_name
                length:entry->d_namlen encoding:NSUTF8StringEncoding];
            if (!name || !p9_valid_name(name)) { failure = EINVAL; break; }
            NSString *childPath = path.length ? [path stringByAppendingFormat:@"/%@", name] : name;
            if (included && ![included containsObject:childPath]) continue;
            int childFD = openat(fd, entry->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            if (childFD < 0) { failure = errno; break; }
            P9Node *child = [self snapshotFD:childFD path:childPath hashes:hashes included:included
                depth:depth + 1 nodes:nodes identities:identities];
            if (!child) { failure = errno; break; }
            child.parent = node;
            children[name] = child;
        }
        closedir(directory);
        if (failure) { errno = failure; return nil; }
        node.children = children;
        node.names = [[children allKeys] sortedArrayUsingSelector:@selector(compare:)];
    }
    struct stat current;
    if (fstat(fd, &current) < 0) return nil;
    if (!p9_same_file(&node->metadata, &current, NO)) { errno = ESTALE; return nil; }
    node->verifiedMetadata = current;
    return node;
}

- (BOOL)start:(NSError **)error
{
    @synchronized (self) {
        pthread_mutex_lock(&_lock);
        BOOL active = _running;
        pthread_mutex_unlock(&_lock);
        if (active) return YES;
        NSMutableDictionary<NSString *, P9Node *> *roots = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, NSNumber *> *identities = [NSMutableDictionary dictionary];
        NSUInteger nodes = 0;
        int failure = 0;
        id expectedValue = self.expectedHashes;
        if (![self.shares isKindOfClass:NSDictionary.class] ||
            (expectedValue && ![expectedValue isKindOfClass:NSDictionary.class])) failure = EINVAL;
        NSDictionary *expected = [expectedValue isKindOfClass:NSDictionary.class] ? [expectedValue copy] : nil;
        if (!failure) {
            for (id share in expected) {
                if (![share isKindOfClass:NSString.class] || !self.shares[share] ||
                    ![expected[share] isKindOfClass:NSDictionary.class]) { failure = EINVAL; break; }
            }
        }
        for (id share in failure ? @{} : self.shares) {
            NSString *rootPath = self.shares[share];
            if (![share isKindOfClass:NSString.class] || !p9_valid_name(share) ||
                ![rootPath isKindOfClass:NSString.class] || !rootPath.isAbsolutePath) {
                failure = EINVAL;
                break;
            }
            NSDictionary<NSString *, NSString *> *hashes = expected[share];
            if (expected && !hashes) { failure = EINVAL; break; }
            NSMutableSet<NSString *> *included = hashes ? [NSMutableSet set] : nil;
            for (NSString *path in hashes) {
                if (![path isKindOfClass:NSString.class] || ![hashes[path] isKindOfClass:NSString.class]) {
                    failure = EINVAL;
                    break;
                }
                NSString *relative = @"";
                for (NSString *name in [path componentsSeparatedByString:@"/"]) {
                    if (!p9_valid_name(name)) { failure = EINVAL; break; }
                    relative = relative.length ? [relative stringByAppendingFormat:@"/%@", name] : name;
                    [included addObject:relative];
                }
                if (failure) break;
            }
            if (failure) break;
            NSData *rootBytes = [rootPath dataUsingEncoding:NSUTF8StringEncoding];
            if (!rootBytes || memchr(rootBytes.bytes, 0, rootBytes.length)) { failure = EINVAL; break; }
            int fd = open([rootPath fileSystemRepresentation],
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            if (fd < 0) { failure = errno; break; }
            P9Node *root = [self snapshotFD:fd path:@"" hashes:hashes included:included
                depth:0 nodes:&nodes identities:identities];
            if (!root) { failure = errno; break; }
            for (NSString *path in hashes) {
                P9Node *node = root;
                for (NSString *name in [path componentsSeparatedByString:@"/"]) node = node.children[name];
                if (!node || !S_ISREG(node->metadata.st_mode)) { failure = ENOENT; break; }
            }
            if (failure) break;
            roots[share] = root;
        }
        if (failure || !roots.count) {
            if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:failure ?: EINVAL userInfo:nil];
            return NO;
        }
        while (dispatch_semaphore_wait(_wake, DISPATCH_TIME_NOW) == 0) {}
        pthread_mutex_lock(&_lock);
        _roots = roots;
        _stopping = NO;
        _running = YES;
        dispatch_group_enter(_workers);
        pthread_mutex_unlock(&_lock);
        dispatch_async(_queue, ^{
            [self runConnections];
            dispatch_group_leave(self->_workers);
        });
        return YES;
    }
}

- (void)stop
{
    @synchronized (self) {
        pthread_mutex_lock(&_lock);
        if (!_running) { pthread_mutex_unlock(&_lock); return; }
        _stopping = YES;
        for (NSNumber *connection in _connections) shutdown(connection.intValue, SHUT_RDWR);
        pthread_mutex_unlock(&_lock);
        dispatch_semaphore_signal(_wake);
        dispatch_group_wait(_workers, DISPATCH_TIME_FOREVER);
        pthread_mutex_lock(&_lock);
        _roots = nil;
        _running = NO;
        pthread_mutex_unlock(&_lock);
    }
}

- (void)runConnections
{
    for (;;) {
        @autoreleasepool {
            pthread_mutex_lock(&_lock);
            BOOL stopping = _stopping;
            pthread_mutex_unlock(&_lock);
            if (stopping) return;
            int fd = [self.transport connectChannel:ASB_CH_9P timeoutMs:1000];
            pthread_mutex_lock(&_lock);
            if (_stopping) {
                pthread_mutex_unlock(&_lock);
                if (fd >= 0) close(fd);
                return;
            }
            if (fd >= 0) {
                [_connections addObject:@(fd)];
                dispatch_group_enter(_workers);
            }
            pthread_mutex_unlock(&_lock);
            if (fd < 0) {
                dispatch_semaphore_wait(_wake, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC));
                continue;
            }
            dispatch_async(_queue, ^{
                @autoreleasepool { [self serveConnection:fd]; }
                pthread_mutex_lock(&self->_lock);
                [self->_connections removeObject:@(fd)];
                close(fd);
                pthread_mutex_unlock(&self->_lock);
                dispatch_group_leave(self->_workers);
            });
        }
    }
}

- (void)serveConnection:(int)fd
{
    struct timeval timeout = {.tv_sec = 15};
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
    NSMutableDictionary<NSNumber *, P9Fid *> *fids = [NSMutableDictionary dictionary];
    uint32_t msize = P9_MSIZE;
    BOOL negotiated = NO;
    uint8_t request[P9_MSIZE];
    uint8_t response[P9_MSIZE];
    while (p9_receive(fd, request, 4)) {
        @autoreleasepool {
            P9Reader header = {request, 4, 0, YES};
            uint32_t length = (uint32_t)p9_read_integer(&header, 4);
            if (length < 7 || length > msize || !p9_receive(fd, request + 4, length - 4)) return;
            P9Reader reader = {request, length, 4, YES};
            uint8_t type = (uint8_t)p9_read_integer(&reader, 1);
            uint16_t tag = (uint16_t)p9_read_integer(&reader, 2);
            P9Writer writer = {response, msize, 0, YES};
            p9_write_integer(&writer, 0, 4);
            p9_write_integer(&writer, type + 1, 1);
            p9_write_integer(&writer, tag, 2);
            int error = 0;
            if (type == P9_TVERSION) {
                uint32_t offered = (uint32_t)p9_read_integer(&reader, 4);
                NSString *version = p9_read_string(&reader);
                if (!reader.valid || reader.position != reader.length || tag != UINT16_MAX || offered < 21) return;
                [fids removeAllObjects];
                msize = MIN(offered, P9_MSIZE);
                negotiated = msize >= 256 && [version isEqualToString:@"9P2000.L"];
                writer.capacity = msize;
                p9_write_integer(&writer, msize, 4);
                p9_write_string(&writer, negotiated ? @"9P2000.L" : @"unknown");
            } else if (!negotiated || tag == UINT16_MAX) {
                error = EINVAL;
            } else {
                switch (type) {
                    case P9_TATTACH: {
                        uint32_t fid = (uint32_t)p9_read_integer(&reader, 4);
                        uint32_t afid = (uint32_t)p9_read_integer(&reader, 4);
                        p9_read_string(&reader);
                        NSString *share = p9_read_string(&reader);
                        p9_read_integer(&reader, 4);
                        if (!reader.valid || reader.position != reader.length) { error = EINVAL; break; }
                        if (fid == UINT32_MAX || afid != UINT32_MAX) { error = EINVAL; break; }
                        if (fids[@(fid)]) { error = EEXIST; break; }
                        if (fids.count >= P9_MAX_FIDS) { error = EMFILE; break; }
                        P9Node *node = _roots[share];
                        if (!node) { error = ENOENT; break; }
                        P9Fid *attached = [P9Fid new];
                        attached.node = node;
                        fids[@(fid)] = attached;
                        p9_write_qid(&writer, node);
                        break;
                    }
                    case P9_TWALK: {
                        uint32_t fid = (uint32_t)p9_read_integer(&reader, 4);
                        uint32_t newfid = (uint32_t)p9_read_integer(&reader, 4);
                        uint16_t count = (uint16_t)p9_read_integer(&reader, 2);
                        if (count > 16) { error = EINVAL; break; }
                        NSMutableArray<NSString *> *names = [NSMutableArray arrayWithCapacity:count];
                        for (uint16_t i = 0; i < count; i++) {
                            NSString *name = p9_read_string(&reader);
                            if (!name) break;
                            [names addObject:name];
                        }
                        if (!reader.valid || reader.position != reader.length || names.count != count) { error = EINVAL; break; }
                        P9Fid *old = fids[@(fid)];
                        if (!old) { error = EBADF; break; }
                        if (old.opened) { error = EBUSY; break; }
                        if (newfid == UINT32_MAX) { error = EINVAL; break; }
                        if (newfid != fid && fids[@(newfid)]) { error = EEXIST; break; }
                        if (newfid != fid && fids.count >= P9_MAX_FIDS) { error = EMFILE; break; }
                        P9Node *node = old.node;
                        NSMutableArray<P9Node *> *walked = [NSMutableArray arrayWithCapacity:count];
                        int walkError = 0;
                        for (NSString *name in names) {
                            if (!S_ISDIR(node->metadata.st_mode)) { walkError = ENOTDIR; break; }
                            if ([name isEqualToString:@"."] || [name isEqualToString:@".."]) {
                                if ([name isEqualToString:@".."]) node = node.parent ?: node;
                                [walked addObject:node];
                                continue;
                            }
                            if (!p9_valid_name(name)) { walkError = EACCES; break; }
                            P9Node *child = node.children[name];
                            if (!child) { walkError = ENOENT; break; }
                            node = child;
                            [walked addObject:node];
                        }
                        if (walkError && !walked.count) { error = walkError; break; }
                        if (!walkError) {
                            P9Fid *destination = [P9Fid new];
                            destination.node = node;
                            fids[@(newfid)] = destination;
                        }
                        p9_write_integer(&writer, walked.count, 2);
                        for (P9Node *step in walked) p9_write_qid(&writer, step);
                        break;
                    }
                    case P9_TLOPEN: {
                        uint32_t fid = (uint32_t)p9_read_integer(&reader, 4);
                        uint32_t flags = (uint32_t)p9_read_integer(&reader, 4);
                        P9Fid *opened = fids[@(fid)];
                        if (!reader.valid || reader.position != reader.length) { error = EINVAL; break; }
                        if (!opened) { error = EBADF; break; }
                        if (opened.opened) { error = EBUSY; break; }
                        if (flags & (3 | 0x40 | 0x200 | 0x400)) { error = EROFS; break; }
                        if (flags & ~(0x800 | 0x8000 | 0x10000 | 0x20000 | 0x80000)) { error = ENOTSUP; break; }
                        if ((flags & 0x10000) && !S_ISDIR(opened.node->metadata.st_mode)) { error = ENOTDIR; break; }
                        opened.opened = YES;
                        p9_write_qid(&writer, opened.node);
                        p9_write_integer(&writer, msize - 24, 4);
                        break;
                    }
                    case P9_TREAD:
                    case P9_TREADDIR: {
                        uint32_t fid = (uint32_t)p9_read_integer(&reader, 4);
                        uint64_t offset = p9_read_integer(&reader, 8);
                        uint32_t count = (uint32_t)p9_read_integer(&reader, 4);
                        P9Fid *opened = fids[@(fid)];
                        if (!reader.valid || reader.position != reader.length) { error = EINVAL; break; }
                        if (!opened || !opened.opened) { error = EBADF; break; }
                        P9Node *node = opened.node;
                        count = MIN(count, msize - 11);
                        size_t countPosition = writer.length;
                        p9_write_integer(&writer, 0, 4);
                        if (type == P9_TREADDIR) {
                            if (!S_ISDIR(node->metadata.st_mode)) { error = ENOTDIR; break; }
                            if (offset > node.names.count) { error = EINVAL; break; }
                            for (NSUInteger index = (NSUInteger)offset; index < node.names.count; index++) {
                                NSString *name = node.names[index];
                                size_t entrySize = 24 + [name lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
                                if (entrySize > count - (writer.length - countPosition - 4)) {
                                    if (writer.length == countPosition + 4 && count) error = EINVAL;
                                    break;
                                }
                                P9Node *child = node.children[name];
                                p9_write_qid(&writer, child);
                                p9_write_integer(&writer, index + 1, 8);
                                p9_write_integer(&writer, S_ISDIR(child->metadata.st_mode) ? 4 : 8, 1);
                                p9_write_string(&writer, name);
                            }
                        } else {
                            if (!S_ISREG(node->metadata.st_mode)) { error = EISDIR; break; }
                            if (offset > INT64_MAX) { error = EOVERFLOW; break; }
                            ssize_t actual = p9_read_node(node, writer.bytes + writer.length, count, (off_t)offset);
                            if (actual < 0) { error = errno; break; }
                            writer.length += (size_t)actual;
                        }
                        P9Writer field = {writer.bytes + countPosition, 4, 0, YES};
                        p9_write_integer(&field, writer.length - countPosition - 4, 4);
                        break;
                    }
                    case P9_TGETATTR: {
                        uint32_t fid = (uint32_t)p9_read_integer(&reader, 4);
                        uint64_t requested = p9_read_integer(&reader, 8);
                        P9Node *node = fids[@(fid)].node;
                        if (!reader.valid || reader.position != reader.length) { error = EINVAL; break; }
                        if (!node) { error = EBADF; break; }
                        const struct stat *info = &node->metadata;
                        p9_write_integer(&writer, requested & 0x7ff, 8);
                        p9_write_qid(&writer, node);
                        p9_write_integer(&writer, (S_ISDIR(info->st_mode) ? 0040000 : 0100000) | (info->st_mode & 0555), 4);
                        p9_write_integer(&writer, info->st_uid, 4);
                        p9_write_integer(&writer, info->st_gid, 4);
                        p9_write_integer(&writer, info->st_nlink, 8);
                        p9_write_integer(&writer, 0, 8);
                        p9_write_integer(&writer, info->st_size, 8);
                        p9_write_integer(&writer, info->st_blksize, 8);
                        p9_write_integer(&writer, info->st_blocks, 8);
                        p9_write_integer(&writer, info->st_atimespec.tv_sec, 8);
                        p9_write_integer(&writer, info->st_atimespec.tv_nsec, 8);
                        p9_write_integer(&writer, info->st_mtimespec.tv_sec, 8);
                        p9_write_integer(&writer, info->st_mtimespec.tv_nsec, 8);
                        p9_write_integer(&writer, info->st_ctimespec.tv_sec, 8);
                        p9_write_integer(&writer, info->st_ctimespec.tv_nsec, 8);
                        for (int i = 0; i < 4; i++) p9_write_integer(&writer, 0, 8);
                        break;
                    }
                    case P9_TCLUNK: {
                        uint32_t fid = (uint32_t)p9_read_integer(&reader, 4);
                        if (!reader.valid || reader.position != reader.length) { error = EINVAL; break; }
                        if (!fids[@(fid)]) { error = EBADF; break; }
                        [fids removeObjectForKey:@(fid)];
                        break;
                    }
                    case 14:
                    case 16:
                    case 18:
                    case 20:
                    case 26:
                    case 32:
                    case 70:
                    case 72:
                    case 74:
                    case 76:
                    case 114:
                    case 118:
                    case 122:
                    case 126:
                        error = EROFS;
                        break;
                    default:
                        error = ENOTSUP;
                        break;
                }
            }
            if (error || !writer.valid) {
                writer = (P9Writer){response, msize, 0, YES};
                p9_write_integer(&writer, 11, 4);
                p9_write_integer(&writer, P9_RLERROR, 1);
                p9_write_integer(&writer, tag, 2);
                p9_write_integer(&writer, p9_linux_error(error ?: EOVERFLOW), 4);
            } else {
                P9Writer size = {response, 4, 0, YES};
                p9_write_integer(&size, writer.length, 4);
            }
            if (!writer.valid || !p9_send(fd, writer.bytes, writer.length)) return;
        }
    }
}

@end
