#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@class VZUSBController;
FOUNDATION_EXPORT NSNotificationName const AsbUsbStorageChanged;

@interface AsbUsbPort : NSObject
@property (nonatomic, readonly) BOOL requiresAccessoryAccess;
@property (atomic) BOOL storageOnline;
- (nullable instancetype)initWithArguments:(NSMutableArray<NSString *> *)arguments;
- (instancetype)initWithController:(VZUSBController *)controller;
- (NSDictionary *)status;
- (BOOL)hasStorage;
- (NSArray<NSDictionary *> *)connectedDevices;
- (uint32_t)setDevice:(nullable NSString *)deviceId connected:(BOOL)connected force:(BOOL)force;
- (nullable NSString *)storageCommand:(char *)watch now:(uint64_t)now;
- (void)storageReport:(const char *)line;
- (void)stop;
@end

NS_ASSUME_NONNULL_END
