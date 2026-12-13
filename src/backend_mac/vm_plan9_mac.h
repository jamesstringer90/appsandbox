#import <Foundation/Foundation.h>

@class AsbIvshmemTransport;

NS_ASSUME_NONNULL_BEGIN

@interface VmPlan9Mac : NSObject

@property (nonatomic, copy, nullable) NSDictionary<NSString *, NSDictionary<NSString *, NSString *> *> *expectedHashes;

- (instancetype)initWithTransport:(AsbIvshmemTransport *)transport
                          shares:(NSDictionary<NSString *, NSString *> *)shares;
- (BOOL)start:(NSError * _Nullable * _Nullable)error;
- (void)stop;

@end

NS_ASSUME_NONNULL_END
