#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@class VZUSBController;

@interface AsbUsbPort : NSObject
@property (nonatomic, readonly) BOOL requiresAccessoryAccess;
- (nullable instancetype)initWithArguments:(NSMutableArray<NSString *> *)arguments;
- (instancetype)initWithController:(VZUSBController *)controller;
- (NSDictionary *)status;
- (BOOL)hasStorage;
- (uint32_t)setDevice:(nullable NSString *)deviceId connected:(BOOL)connected;
- (void)stop;
@end

NS_ASSUME_NONNULL_END
