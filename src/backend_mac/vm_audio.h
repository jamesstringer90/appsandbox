#import <Foundation/Foundation.h>

@interface AsbVmAudio : NSObject
@property(nonatomic) BOOL audioMuted;
- (instancetype)initWithVmId:(uint64_t)identity;
- (void)stop;
@end
