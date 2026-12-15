#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "../core/protocol.h"
#include "../../tools/transport/asb_gpu_display.h"

NS_ASSUME_NONNULL_BEGIN

/* A frame owns its producer slot until all viewer GPU reads release it. */
@interface AsbGpuDisplayFrame : NSObject
@property(nonatomic, readonly) id<MTLTexture> texture;
@property(nonatomic, readonly) uint64_t receivedTicks;
@property(nonatomic, readonly) AsbDirectFrame packet;
- (nullable const void *)completedPixels;
@end

/* The GPU worker's optional video plane. Control, cursor and input stay on ivshmem. */
@interface AsbGpuDisplay : NSObject
- (nullable instancetype)initWithSocketPath:(NSString *)path
                                     device:(id<MTLDevice>)device
                                     source:(DisplayGpuPacket)source
                                   ownerUID:(uid_t)ownerUID
                             frameAvailable:(dispatch_block_t)frameAvailable
                               disconnected:(dispatch_block_t)disconnected;
- (void)start;
- (void)invalidate;
- (nullable AsbGpuDisplayFrame *)pendingFrame;
- (nullable AsbGpuDisplayFrame *)takeFrame;
@end

NS_ASSUME_NONNULL_END
