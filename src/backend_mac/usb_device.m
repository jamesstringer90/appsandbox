#import "usb_device.h"
#import <AccessoryAccess/AccessoryAccess.h>
#import <DiskArbitration/DiskArbitration.h>
#import <Virtualization/Virtualization.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#import <IOKit/usb/USB.h>
#import <IOUSBHost/IOUSBHost.h>
#include "usb_transfer.h"
#include "api_operations.h"
#include "../../tools/transport/asb_automation.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

NSNotificationName const AsbUsbStorageChanged = @"AsbUsbStorageChanged";

enum {
    UsbImport = 0x01118003,
    UsbImported = 0x01110003,
    UsbDevice = 0x00010001,
    UsbSubmit = 1,
    UsbUnlink = 2,
    UsbCompleted = 3,
    UsbUnlinked = 4,
    UsbHeader = 48,
    UsbIsoDescriptor = 16,
    UsbIsoAsap = 2,
    UsbIsoDepth = 12,
};

@interface AsbUsbConnection : NSObject {
@public
    AsbUsbStorage _storage;
}
@property (nonatomic, weak) AsbUsbPort *owner;
@property (nonatomic, copy) NSString *path;
@property (nonatomic, readonly) NSDictionary *current;
@property (nonatomic, readonly) VZUSBPassthroughDevice *passthrough;
@property (nonatomic, readonly) BOOL changing;
@property (atomic) BOOL attachingStorage;
@property (nonatomic, copy) NSDictionary *restartMatch;
- (NSString *)restartDevice:(NSString *)identifier;
- (uint32_t)connect:(NSString *)deviceId ejectMedia:(uint64_t *)media;
- (void)returnStorage;
- (void)disconnectWhenReady:(void (^)(uint32_t))completion;
- (void)changeController:(VZUSBController *)controller accessory:(AAUSBAccessory *)accessory
              completion:(void (^)(uint32_t))completion;
- (void)disconnect;
@end

@interface AsbUsbAccessories : NSObject <AAUSBAccessoryListener>
@property (nonatomic, readonly) NSMutableDictionary<NSString *, AAUSBAccessory *> *devices;
@property (nonatomic, readonly) BOOL failed;
- (void)stop;
@end

static dispatch_queue_t usbQueue;
static NSMutableDictionary<NSString *, AsbUsbConnection *> *claimed;
static AsbUsbAccessories *accessories;
static unsigned accessoryUsers;

static NSString *deviceIdentifier(uint64_t entry) {
    return [NSString stringWithFormat:@"usb-%016llx", (unsigned long long)entry];
}

@implementation AsbUsbAccessories {
    BOOL _registered;
}

- (instancetype)init {
    if (!(self = [super init])) return nil;
    _devices = [NSMutableDictionary dictionary];
    [AAUSBAccessoryManager.sharedManager registerListener:self withMatchingCriteria:@[]
        completionHandler:^(NSArray<AAUSBAccessory *> *devices, NSError *error) {
            dispatch_async(usbQueue, ^{
                self->_registered = !error;
                if (self != accessories) {
                    [self stop];
                    return;
                }
                if (error) {
                    @synchronized (claimed) { self->_failed = YES; }
                    NSLog(@"USB accessory access failed: %@", error.localizedDescription);
                    return;
                }
                @synchronized (claimed) {
                    for (AAUSBAccessory *device in devices)
                        self->_devices[deviceIdentifier(device.registryID)] = device;
                }
            });
        }];
    return self;
}

- (void)stop {
    if (_registered) [AAUSBAccessoryManager.sharedManager unregisterListener:self completionHandler:^{}];
}

- (void)usbAccessoryDidConnect:(AAUSBAccessory *)accessory {
    dispatch_async(usbQueue, ^{
        @synchronized (claimed) { self->_devices[deviceIdentifier(accessory.registryID)] = accessory; }
    });
}

- (void)usbAccessoryDidDisconnect:(AAUSBAccessory *)accessory {
    dispatch_async(usbQueue, ^{
        if (self != accessories) return;
        NSString *identifier = deviceIdentifier(accessory.registryID);
        @synchronized (claimed) { [self->_devices removeObjectForKey:identifier]; }
        AsbUsbConnection *port = claimed[identifier];
        if (port.passthrough && !port.changing)
            [port changeController:nil accessory:nil completion:nil];
    });
}

@end

static id property(io_service_t node, NSString *key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(node, (__bridge CFStringRef)key, NULL, 0));
}

static unsigned usbSpeed(io_service_t node) {
    NSNumber *speed = property(node, @"Device Speed");
    static const unsigned speeds[] = { 1, 2, 3, 5, 6, 6 };
    if (![speed isKindOfClass:NSNumber.class] || speed.unsignedIntValue >= sizeof(speeds) / sizeof(*speeds))
        return 0;
    return speeds[speed.unsignedIntValue];
}

static BOOL builtIn(io_service_t node, NSString *key) {
    id value = property(node, key);
    return [value isKindOfClass:NSData.class] || ([value respondsToSelector:@selector(boolValue)] && [value boolValue]);
}

static BOOL deviceReady(io_service_t node) {
    uint32_t busy;
    return IOServiceGetBusyState(node, &busy) == KERN_SUCCESS && !busy && IORegistryEntryInPlane(node, kIOServicePlane);
}

static NSDictionary *selection(io_service_t node, BOOL assigned, BOOL *storage, BOOL *gip, unsigned *speed,
                               uint64_t *drive, BOOL *emptyReader) {
    uint64_t entry;
    if (IORegistryEntryGetRegistryEntryID(node, &entry) != KERN_SUCCESS) return nil;
    NSString *identifier = deviceIdentifier(entry);
    AAUSBAccessory *accessory;
    @synchronized (claimed) {
        accessory = accessories.devices[identifier];
        if (claimed[identifier] || assigned != (accessory != nil)) return nil;
        for (NSString *key in claimed) {
            NSDictionary *match = claimed[key].restartMatch;
            boolean_t matches;
            if (match && IOServiceMatchPropertyTable(node, (__bridge CFDictionaryRef)match, &matches) == KERN_SUCCESS &&
                matches) return nil;
        }
    }
    if (!assigned) {
        unsigned value = usbSpeed(node);
        if (!value) return nil;
        if (speed) *speed = value;
    }
    unsigned deviceClass = [property(node, @"bDeviceClass") unsignedIntValue];
    BOOL massStorage = deviceClass == 8;
    if (builtIn(node, @"non-removable") || builtIn(node, @"Built-In") || builtIn(node, @"built-in") ||
        asb_usb_excluded(deviceClass,
                         [property(node, @"bDeviceSubClass") unsignedIntValue],
                         [property(node, @"bDeviceProtocol") unsignedIntValue])) return nil;
    NSData *configuration = accessory.configurationDescriptorData;
    if (assigned && !configuration.length) return nil;
    if (configuration) {
        NSData *device = accessory.deviceDescriptorData;
        AsbUsbConfig config;
        if (device.length < sizeof(config.descriptor) || configuration.length > UINT16_MAX ||
            !asb_usb_parse_config(&config, device.bytes, configuration.bytes, (unsigned)configuration.length)) return nil;
        massStorage |= config.storage;
    }
    NSNumber *vendor = property(node, @"idVendor"), *product = property(node, @"idProduct");
    NSString *name = property(node, @"USB Product Name");
    if (![vendor isKindOfClass:NSNumber.class] || ![product isKindOfClass:NSNumber.class]) return nil;
    if (![name isKindOfClass:NSString.class] || !name.length) name = @"USB device";
    io_iterator_t children;
    if (IORegistryEntryCreateIterator(node, kIOServicePlane, kIORegistryIterateRecursively, &children) != KERN_SUCCESS)
        return nil;
    BOOL excluded = NO;
    BOOL inUse = NO;
    BOOL hasMedia = NO;
    BOOL externalUSB = NO;
    BOOL ejectable = NO;
    uint64_t whole = 0;
    NSUInteger disks = 0;
    NSString *diskName = nil;
    io_service_t child;
    while (!excluded && (child = IOIteratorNext(children))) {
        BOOL interface = IOObjectConformsTo(child, "IOUSBHostInterface");
        unsigned cls = interface ? [property(child, @"bInterfaceClass") unsignedIntValue] : 0;
        if (interface) {
            unsigned sub = [property(child, @"bInterfaceSubClass") unsignedIntValue];
            unsigned protocol = [property(child, @"bInterfaceProtocol") unsignedIntValue];
            excluded = asb_usb_excluded(cls, sub, protocol);
            if (gip && asb_usb_gip_interface([property(child, @"bInterfaceNumber") unsignedIntValue],
                    [property(child, @"bNumEndpoints") unsignedIntValue], cls, sub, protocol)) *gip = YES;
        }
        BOOL media = IOObjectConformsTo(child, "IOMedia");
        if (IOObjectConformsTo(child, "IOBlockStorageDevice") && ++disks == 1) {
            NSDictionary *protocol = property(child, @"Protocol Characteristics");
            externalUSB = [protocol isKindOfClass:NSDictionary.class] &&
                [protocol[@"Physical Interconnect"] isEqual:@"USB"] &&
                [protocol[@"Physical Interconnect Location"] isEqual:@"External"];
            NSDictionary *info = property(child, @"Device Characteristics");
            if ([info isKindOfClass:NSDictionary.class]) {
                NSCharacterSet *space = NSCharacterSet.whitespaceAndNewlineCharacterSet;
                NSString *model = info[@"Product Name"], *maker = info[@"Vendor Name"];
                if ([model isKindOfClass:NSString.class]) diskName = [model stringByTrimmingCharactersInSet:space];
                if (diskName.length && [maker isKindOfClass:NSString.class]) {
                    maker = [maker stringByTrimmingCharactersInSet:space];
                    if (maker.length && ![diskName localizedCaseInsensitiveContainsString:maker])
                        diskName = [NSString stringWithFormat:@"%@ %@", maker, diskName];
                }
            }
        }
        if (media || cls == 8) massStorage = YES;
        if (media) {
            hasMedia = YES;
            if ([property(child, @"Leaf") boolValue] && [property(child, @"Open") boolValue]) inUse = YES;
            if (!assigned && !whole && [property(child, @"Whole") boolValue] &&
                !IOObjectConformsTo(child, "IOCDMedia") && !IOObjectConformsTo(child, "IODVDMedia") &&
                !IOObjectConformsTo(child, "IOBDMedia")) {
                ejectable = [property(child, @"Ejectable") boolValue];
                IORegistryEntryGetRegistryEntryID(child, &whole);
            }
        }
        excluded = excluded || IOObjectConformsTo(child, "IONetworkController") ||
                   IOObjectConformsTo(child, "IONetworkInterface") ||
                   IOObjectConformsTo(child, "IOUserNetworkEthernet");
        IOObjectRelease(child);
    }
    BOOL valid = IOIteratorIsValid(children);
    IOObjectRelease(children);
    if (disks != 1 || (!ejectable && !(externalUSB && inUse))) whole = 0;
    if (excluded || !valid || (inUse && !whole) || (whole && !drive) || (!assigned && !deviceReady(node))) return nil;
    if (drive) *drive = whole;
    if (disks == 1 && diskName.length) name = diskName;
    if (storage) *storage = massStorage;
    if (emptyReader) *emptyReader = massStorage && disks > 1 && !hasMedia;
    return @{@"deviceId":identifier, @"name":[NSString stringWithFormat:@"%@ (%04X:%04X)",
        name, vendor.unsignedShortValue, product.unsignedShortValue]};
}

static void diskFinished(DADiskRef disk, DADissenterRef error, void *context) {
    *(DAReturn *)context = error ? DADissenterGetStatus(error) : kDAReturnSuccess;
    CFRunLoopStop(CFRunLoopGetCurrent());
}

static uint32_t releaseMedia(DADiskRef disk, io_service_t media, BOOL eject, NSTimeInterval deadline) {
    io_service_t current = DADiskCopyIOMedia(disk);
    BOOL match = current && IOObjectIsEqualTo(media, current);
    if (current) IOObjectRelease(current);
    if (!match) return ASB_USB_UNAVAILABLE;
    NSTimeInterval remaining = deadline - NSProcessInfo.processInfo.systemUptime;
    if (remaining <= 0) return ASB_TIMEOUT;
    DAReturn status = -1;
    if (eject) DADiskEject(disk, kDADiskEjectOptionDefault, diskFinished, &status);
    else DADiskUnmount(disk, kDADiskUnmountOptionWhole, diskFinished, &status);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, remaining, false);
    if (status == -1) return ASB_TIMEOUT;
    if (!status || (!eject && status == kDAReturnNotMounted)) return ASB_OK;
    if (status == unix_err(EBUSY) || status == kDAReturnBusy || status == kDAReturnExclusiveAccess)
        return ASB_USB_DRIVE_BUSY;
    return ASB_USB_CAPTURE_FAILED;
}

static uint32_t ejectDrive(uint64_t entry) {
    io_service_t media = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry));
    if (!media) return ASB_USB_UNAVAILABLE;
    DASessionRef session = DASessionCreate(NULL);
    DADiskRef disk = session ? DADiskCreateFromIOMedia(NULL, session, media) : NULL;
    NSDictionary *info = disk ? CFBridgingRelease(DADiskCopyDescription(disk)) : nil;
    uint32_t result = ASB_USB_CAPTURE_FAILED;
    BOOL ejectable = [info[(__bridge NSString *)kDADiskDescriptionMediaEjectableKey] boolValue];
    if ([info[(__bridge NSString *)kDADiskDescriptionDeviceInternalKey] isEqual:@NO] &&
        [info[(__bridge NSString *)kDADiskDescriptionMediaWholeKey] boolValue] &&
        (ejectable || [info[(__bridge NSString *)kDADiskDescriptionDeviceProtocolKey] isEqual:@"USB"])) {
        DASessionScheduleWithRunLoop(session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + 30;
        result = releaseMedia(disk, media, NO, deadline);
        if (!result && ejectable) result = releaseMedia(disk, media, YES, deadline);
        DASessionUnscheduleFromRunLoop(session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    }
    if (disk) CFRelease(disk);
    if (session) CFRelease(session);
    IOObjectRelease(media);
    return result;
}

static NSArray *availableDevices(BOOL assigned) {
    NSMutableArray *result = [NSMutableArray array];
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &it) == KERN_SUCCESS) {
        io_service_t node;
        while ((node = IOIteratorNext(it))) {
            uint64_t drive;
            NSDictionary *item = selection(node, assigned, NULL, NULL, NULL, &drive, NULL);
            if (item) [result addObject:item];
            IOObjectRelease(node);
        }
        IOObjectRelease(it);
    }
    return result;
}

@interface AsbUsbPort () <VZUSBControllerDelegate>
- (void)storageChanged;
@end

@implementation AsbUsbPort {
    NSArray<AsbUsbConnection *> *_connections;
    NSString *_directory;
    VZUSBController *_controller;
    BOOL _storageOnline;
}

+ (void)initialize {
    if (self == AsbUsbPort.class) {
        usbQueue = dispatch_queue_create("app.appsandbox.usb", DISPATCH_QUEUE_SERIAL);
        claimed = [NSMutableDictionary dictionary];
    }
}

- (instancetype)init {
    if (!(self = [super init])) return nil;
    NSMutableArray *ports = [NSMutableArray arrayWithCapacity:ASB_USB_PORTS];
    for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
        AsbUsbConnection *port = [AsbUsbConnection new];
        port.owner = self;
        [ports addObject:port];
    }
    _connections = ports;
    return self;
}

- (instancetype)initWithController:(VZUSBController *)controller {
    if (!(self = [self init])) return nil;
    _controller = controller;
    controller.delegate = self;
    dispatch_async(usbQueue, ^{
        if (!accessories) {
            AsbUsbAccessories *listener = [AsbUsbAccessories new];
            @synchronized (claimed) { accessories = listener; }
        }
        ++accessoryUsers;
    });
    return self;
}

- (BOOL)requiresAccessoryAccess {
    return _controller != nil;
}

- (void)usbController:(VZUSBController *)controller usbPassthroughDeviceDidDisconnect:(VZUSBPassthroughDevice *)device {
    dispatch_async(usbQueue, ^{
        for (AsbUsbConnection *port in self->_connections)
            if (port.passthrough == device) [port disconnect];
    });
}

- (instancetype)initWithArguments:(NSMutableArray<NSString *> *)arguments {
    if (!(self = [self init])) return nil;
    char directory[] = "/private/tmp/asb-usb.XXXXXX";
    if (!mkdtemp(directory)) return nil;
    _directory = [NSString stringWithUTF8String:directory];
    for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
        AsbUsbConnection *port = _connections[i];
        port.path = [NSString stringWithFormat:@"%@/device%u", _directory, i];
        [arguments addObjectsFromArray:@[@"-chardev",
            [NSString stringWithFormat:@"socket,id=usbhost%u,path=%@,server=on,wait=off", i, port.path],
            @"-device", [NSString stringWithFormat:@"usb-ip,bus=usb.0,port=%u,chardev=usbhost%u,busid=asb", i + 4, i]]];
    }
    return self;
}

- (void)storageChanged {
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:AsbUsbStorageChanged object:self];
    });
}

- (BOOL)storageOnline {
    @synchronized (self) { return _storageOnline; }
}

- (void)setStorageOnline:(BOOL)online {
    @synchronized (self) {
        if (_storageOnline == online) return;
        _storageOnline = online;
    }
    [self storageChanged];
}

- (unsigned)storageDrives:(AsbUsbStorage **)drives {
    unsigned count = 0;
    for (AsbUsbConnection *port in _connections)
        if (port->_storage.key.token && (!_controller || port.passthrough)) drives[count++] = &port->_storage;
    return count;
}

- (NSString *)storageCommand:(char *)watch now:(uint64_t)now {
    @synchronized (self) {
        if (!_storageOnline) return nil;
        AsbUsbStorage *drives[ASB_USB_PORTS];
        unsigned count = [self storageDrives:drives];
        char command[USB_WATCH_SIZE];
        int change = asb_usb_command(drives, count, watch, command, now);
        if (change) [self storageChanged];
        if (change > 0) return [NSString stringWithUTF8String:command];
    }
    return nil;
}

- (void)storageReport:(const char *)line {
    @synchronized (self) {
        if (!_storageOnline) return;
        AsbUsbStorage *drives[ASB_USB_PORTS];
        unsigned count = [self storageDrives:drives];
        AsbUsbStorage *drive = asb_usb_report(drives, count, line);
        if (!drive) return;
        [self storageChanged];
        if (drive->state != USB_STORAGE_EJECTED) return;
        uint32_t token = drive->key.token;
        dispatch_async(usbQueue, ^{
            for (AsbUsbConnection *port in self->_connections)
                if (port->_storage.key.token == token && !port.changing) [port returnStorage];
        });
    }
}

- (BOOL)hasStorage {
    @synchronized (self) {
        for (AsbUsbConnection *port in _connections)
            if (port.attachingStorage || port->_storage.key.token) return YES;
    }
    return NO;
}

- (NSArray<NSDictionary *> *)connectedDevices {
    NSMutableArray *current = [NSMutableArray array];
    @synchronized (self) {
        AsbUsbStorage *drives[ASB_USB_PORTS];
        unsigned count = [self storageDrives:drives];
        for (AsbUsbConnection *port in _connections) {
            if (!port.current || (_controller && !port.passthrough)) continue;
            if (!port->_storage.key.token) {
                [current addObject:port.current];
                continue;
            }
            NSMutableDictionary *device = [port.current mutableCopy];
            UsbStorageState state = asb_usb_state(drives, count, &port->_storage, _storageOnline);
            device[@"storageState"] = @(asb_usb_storage_state(state));
            [current addObject:device];
        }
    }
    return current;
}

- (NSDictionary *)status {
    NSUInteger capacity;
    @synchronized (self) { capacity = _connections.count; }
    if (_controller) {
        @synchronized (claimed) { if (accessories.failed) capacity = 0; }
    }
    return @{@"supported":@(capacity != 0), @"capacity":@(capacity),
             @"connected":self.connectedDevices, @"available":capacity ? availableDevices(self.requiresAccessoryAccess) : @[]};
}

- (uint32_t)setDevice:(NSString *)deviceId connected:(BOOL)connected force:(BOOL)force {
    if (force && (connected || !deviceId)) return ASB_INVALID;
    if ((connected || deviceId) && (![deviceId isKindOfClass:NSString.class] || deviceId.length != 20))
        return ASB_INVALID;
    if (NSThread.isMainThread) return ASB_BUSY;
    __block uint32_t result = ASB_OK;
    __block uint64_t media = 0;
    __block AsbUsbConnection *preparing = nil;
    __block dispatch_semaphore_t finished = nil;
    __block BOOL pending = NO;
    dispatch_sync(usbQueue, ^{
        if (!self->_connections) {
            result = ASB_NOT_READY;
            return;
        }
        if (self->_controller && accessories.failed) {
            result = ASB_NOT_IMPLEMENTED;
            return;
        }
        unsigned occupied = 0, matches = 0, index;
        for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
            AsbUsbConnection *port = self->_connections[i];
            if (port.changing) {
                result = ASB_BUSY;
                return;
            }
            if (!port.current) continue;
            occupied |= 1u << i;
            if (!connected && [port.current[@"deviceId"] isEqual:deviceId]) matches |= 1u << i;
        }
        result = asb_usb_select_port(occupied, matches, connected, deviceId != nil, &index);
        if (result == ASB_NOT_FOUND) result = ASB_USB_UNAVAILABLE;
        if (result || index == ASB_USB_PORTS) return;
        AsbUsbConnection *selected = self->_connections[index];
        if (connected) {
            result = [selected connect:deviceId ejectMedia:&media];
            if (!result && (media || selected.restartMatch)) {
                preparing = selected;
                @synchronized (claimed) { claimed[deviceId] = selected; }
                return;
            }
            selected.attachingStorage = NO;
            if (result) return;
        } else if (selected->_storage.key.token) {
            UsbStorageState state;
            @synchronized (self) {
                AsbUsbStorage *drives[ASB_USB_PORTS];
                unsigned count = [self storageDrives:drives];
                state = asb_usb_request(drives, count, &selected->_storage, self->_storageOnline, force);
            }
            if (state == USB_STORAGE_OFFLINE) result = ASB_USB_AGENT_REQUIRED;
            else if (state == USB_STORAGE_MANUAL) result = ASB_USB_MANUAL_EJECT;
            else if (asb_usb_returning(state)) [selected returnStorage];
            [self storageChanged];
            return;
        }
        if (self->_controller || !connected) {
            finished = dispatch_semaphore_create(0);
            pending = YES;
            __weak AsbUsbConnection *port = selected;
            void (^done)(uint32_t) = ^(uint32_t status) {
                if (!pending) {
                    if (connected && !status) [port changeController:nil accessory:nil completion:nil];
                    return;
                }
                pending = NO;
                result = status;
                dispatch_semaphore_signal(finished);
            };
            if (self->_controller)
                [selected changeController:self->_controller accessory:connected ? accessories.devices[deviceId] : nil completion:done];
            else [selected disconnectWhenReady:done];
        }
    });
    if (preparing) {
        NSString *target = deviceId;
        if (media) result = ejectDrive(media);
        else {
            target = [preparing restartDevice:deviceId];
            if (!target) result = ASB_USB_CAPTURE_FAILED;
        }
        dispatch_sync(usbQueue, ^{
            @synchronized (claimed) { [claimed removeObjectForKey:deviceId]; }
            if (!self->_connections) result = ASB_USB_SESSION_ENDED;
            if (preparing.attachingStorage) preparing.restartMatch = nil;
            if (!result) result = [preparing connect:target ejectMedia:NULL];
            if (result && !media) [preparing disconnect];
            preparing.attachingStorage = NO;
        });
    }
    if (finished && dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC))) {
        dispatch_sync(usbQueue, ^{
            if (pending) {
                pending = NO;
                result = ASB_TIMEOUT;
            }
        });
    }
    return result;
}

- (void)stop {
    dispatch_async(usbQueue, ^{
        if (!self->_connections) return;
        for (AsbUsbConnection *port in self->_connections) {
            if (!port.restartMatch || port.current) [port disconnect];
            if (port.path) unlink(port.path.fileSystemRepresentation);
        }
        if (self->_directory) rmdir(self->_directory.fileSystemRepresentation);
        if (self->_controller && --accessoryUsers == 0) {
            [accessories stop];
            @synchronized (claimed) { accessories = nil; }
        }
        @synchronized (self) { self->_connections = nil; }
    });
}

@end

@implementation AsbUsbConnection {
    IOUSBHostDevice *_device;
    NSString *_controllerName;
    unsigned _controllerSpeed;
    IOUSBHostInterface *_interfaces[ASB_USB_INTERFACES];
    IOUSBHostPipe *_pipes[ASB_USB_ENDPOINTS];
    AsbUsbConfig _config;
    dispatch_queue_t _ioQueue;
    dispatch_io_t _channel;
    NSMutableIndexSet *_pending[ASB_USB_ENDPOINTS];
    NSUInteger _queued;
    BOOL _closing;
    uint64_t _configuringUntil;
    BOOL _started;
    dispatch_semaphore_t _terminated;
    void (^_completion)(uint32_t);
}

- (BOOL)changing {
    return _closing || _completion || _attachingStorage || (_restartMatch && !_current);
}

- (void)changeController:(VZUSBController *)controller accessory:(AAUSBAccessory *)accessory
              completion:(void (^)(uint32_t))completion {
    NSDictionary *item = _current;
    VZUSBPassthroughDevice *active = _passthrough;
    _completion = completion ?: ^(uint32_t status) {};
    dispatch_async(dispatch_get_main_queue(), ^{
        NSError *error = nil;
        VZUSBPassthroughDevice *device = active;
        if (accessory) {
            VZUSBPassthroughDeviceConfiguration *config =
                [[VZUSBPassthroughDeviceConfiguration alloc] initWithDevice:accessory];
            device = [[VZUSBPassthroughDevice alloc] initWithConfiguration:config error:&error];
        }
        void (^finish)(NSError *) = ^(NSError *failure) {
            BOOL attached = device.usbController != nil;
            dispatch_async(usbQueue, ^{
                if (self->_current != item) {
                    if (accessory && attached) dispatch_async(dispatch_get_main_queue(), ^{
                        [device.usbController detachDevice:device completionHandler:^(NSError *ignored) {}];
                    });
                    return;
                }
                void (^done)(uint32_t) = self->_completion;
                self->_completion = nil;
                if (attached) {
                    @synchronized (self.owner) { self->_passthrough = device; }
                } else [self disconnect];
                if (accessory && accessories.devices[item[@"deviceId"]] != accessory) {
                    if (attached) [self changeController:nil accessory:nil completion:nil];
                    done(ASB_USB_UNAVAILABLE);
                } else {
                    done(failure || attached != (accessory != nil) ? ASB_USB_CAPTURE_FAILED : ASB_OK);
                }
            });
        };
        if (accessory && device) [controller attachDevice:device completionHandler:finish];
        else if (active.usbController) [active.usbController detachDevice:active completionHandler:finish];
        else finish(error);
    });
}

- (void)closeChannel {
    if (_channel) dispatch_io_close(_channel, DISPATCH_IO_STOP);
    _channel = nil;
    _queued = 0;
}

- (void)invalidate {
    IOUSBHostDevice *device = _device;
    [self closeChannel];
    dispatch_async(usbQueue, ^{
        if (device && self->_device == device) [self disconnect];
    });
}

- (void)returnStorage {
    if (!_passthrough) {
        [self disconnect];
        return;
    }
    __weak AsbUsbConnection *weakSelf = self;
    [self changeController:nil accessory:nil completion:^(uint32_t status) {
        AsbUsbConnection *port = weakSelf;
        if (status && port && port.current) {
            @synchronized (port.owner) { port->_storage.state = USB_STORAGE_MANUAL; }
            [port.owner storageChanged];
        }
    }];
}

static uint32_t gipPacket(void *context, uint8_t address, uint8_t *data, unsigned size, unsigned timeout, unsigned *actual) {
    AsbUsbConnection *port = (__bridge AsbUsbConnection *)context;
    IOUSBHostPipe *pipe = port->_pipes[asb_usb_endpoint(address)];
    BOOL input = (address & 0x80) != 0;
    NSMutableData *buffer = input ? [NSMutableData dataWithLength:size] : [NSMutableData dataWithBytes:data length:size];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSUInteger bytes = 0;
    if (![pipe enqueueIORequestWithData:buffer completionTimeout:0 error:NULL
        completionHandler:^(IOReturn status, NSUInteger transferred) {
            if (status == kIOReturnSuccess) bytes = transferred;
            dispatch_semaphore_signal(done);
        }]) return ASB_USB_CAPTURE_FAILED;
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, timeout * NSEC_PER_MSEC))) {
        [pipe abortWithOption:IOUSBHostAbortOptionSynchronous error:NULL];
        return ASB_TIMEOUT;
    }
    if (!bytes || bytes > size) return ASB_USB_CAPTURE_FAILED;
    if (input) memcpy(data, buffer.bytes, bytes);
    *actual = (unsigned)bytes;
    return ASB_OK;
}

static uint64_t deviceArrival(void *context) {
    NSDictionary *match = (__bridge NSDictionary *)context;
    io_service_t next = IOServiceGetMatchingService(kIOMainPortDefault, (__bridge_retained CFDictionaryRef)match);
    if (!next) return 0;
    uint64_t entry = 0;
    if (deviceReady(next)) IORegistryEntryGetRegistryEntryID(next, &entry);
    IOObjectRelease(next);
    return entry;
}

static void controllerPublished(void *context, io_iterator_t iterator) {
    io_service_t *next = context;
    io_service_t node;
    while ((node = IOIteratorNext(iterator))) {
        if (!*next) *next = node;
        else IOObjectRelease(node);
    }
}

- (uint64_t)openReturningController:(uint64_t)previous {
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (!port) return 0;
    CFRunLoopSourceRef source = IONotificationPortGetRunLoopSource(port);
    io_service_t node = IO_OBJECT_NULL;
    io_iterator_t iterator;
    uint64_t entry = 0;
    if (source && IOServiceAddMatchingNotification(port, kIOFirstPublishNotification,
            (__bridge_retained CFDictionaryRef)_restartMatch, controllerPublished, &node, &iterator) == KERN_SUCCESS) {
        controllerPublished(&node, iterator);
        if (!node) {
            CFStringRef mode = CFSTR("app.appsandbox.usb.arrival");
            CFRunLoopAddSource(CFRunLoopGetCurrent(), source, mode);
            CFRunLoopRunInMode(mode, ASB_USB_GIP_RECONNECT_MS / 1000.0, true);
            CFRunLoopRemoveSource(CFRunLoopGetCurrent(), source, mode);
        }
        if (node) {
            if (IORegistryEntryGetRegistryEntryID(node, &entry) != KERN_SUCCESS || entry == previous ||
                ![self openDevice:node options:IOUSBHostObjectInitOptionsNone]) entry = 0;
            mach_timespec_t timeout = { 2, 0 };
            if (entry && IOServiceWaitQuiet(node, &timeout) != KERN_SUCCESS) entry = 0;
            IOObjectRelease(node);
        }
        IOObjectRelease(iterator);
    }
    IONotificationPortDestroy(port);
    return entry;
}

- (void)closeInterfaces {
    [self closeChannel];
    for (unsigned i = 0; i < ASB_USB_ENDPOINTS; i++) {
        _pending[i] = nil;
        _pipes[i] = nil;
    }
    for (unsigned i = 0; i < ASB_USB_INTERFACES; i++) {
        [_interfaces[i] destroy];
        _interfaces[i] = nil;
    }
}

- (BOOL)closeDeviceAfterReset:(BOOL)reset restoreDriver:(BOOL)restore {
    [self closeInterfaces];
    BOOL departed = reset && !dispatch_semaphore_wait(_terminated,
        dispatch_time(DISPATCH_TIME_NOW, ASB_USB_GIP_RECONNECT_MS * NSEC_PER_MSEC));
    if (restore && !departed && _device.ioService && deviceReady(_device.ioService)) [_device resetWithError:NULL];
    [_device destroy];
    _terminated = nil;
    return departed;
}

- (NSString *)restartDevice:(NSString *)identifier {
    uint64_t previous = strtoull(identifier.UTF8String + 4, NULL, 16);
    if (!_current) {
        io_service_t node = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(previous));
        if (!node) return nil;
        if (self.attachingStorage) {
            BOOL captured = deviceReady(node) && [self openDevice:node options:IOUSBHostObjectInitOptionsDeviceCapture];
            IOObjectRelease(node);
            if (!captured) return nil;
            IOUSBDeviceRequest status = { 0x80, kUSBRqGetStatus, 0, 0, 2 };
            NSMutableData *data = [NSMutableData dataWithLength:2];
            NSUInteger bytes = 0;
            if ([_device sendDeviceRequest:status data:data bytesTransferred:&bytes completionTimeout:1 error:NULL] &&
                bytes == data.length) return identifier;
            [_device destroy];
            _device = nil;
            uint64_t entry = asb_usb_wait_for_arrival(previous, asb_usb_now_ms() + ASB_USB_GIP_RECONNECT_MS,
                deviceArrival, (__bridge void *)_restartMatch);
            return entry ? deviceIdentifier(entry) : nil;
        }
        BOOL captured = [self capture:node storageInterface:NULL];
        IOObjectRelease(node);
        if (!captured) {
            [self closeDeviceAfterReset:NO restoreDriver:NO];
            _device = nil;
            return nil;
        }
    } else {
        [self closeChannel];
        [_device abortDeviceRequestsWithOption:IOUSBHostAbortOptionSynchronous error:NULL];
        for (unsigned i = 2; i < ASB_USB_ENDPOINTS; i++)
            [_pipes[i] abortWithOption:IOUSBHostAbortOptionSynchronous error:NULL];
    }
    BOOL present = _device.ioService && dispatch_semaphore_wait(_terminated, DISPATCH_TIME_NOW);
    BOOL reset = present && !asb_usb_restart_gip(&_config, gipPacket, (__bridge void *)self);
    BOOL departed = [self closeDeviceAfterReset:reset restoreDriver:_current && present];
    if (!_current) _device = nil;
    if (!departed) return nil;
    uint64_t entry = _current ? asb_usb_wait_for_arrival(previous, asb_usb_now_ms() + ASB_USB_GIP_RECONNECT_MS,
        deviceArrival, (__bridge void *)_restartMatch) : [self openReturningController:previous];
    return entry ? deviceIdentifier(entry) : nil;
}

- (void)disconnectWhenReady:(void (^)(uint32_t))completion {
    _completion = completion;
    unsigned delay = asb_usb_remaining_ms(_configuringUntil);
    if (!delay) {
        [self disconnect];
        return;
    }
    IOUSBHostDevice *device = _device;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * NSEC_PER_MSEC), usbQueue, ^{
        if (self->_device == device && self->_completion) [self disconnect];
    });
}

- (void)finishDisconnect:(uint32_t)result {
    _device = nil;
    _configuringUntil = 0;
    _closing = NO;
    if (_current) {
        @synchronized (claimed) { [claimed removeObjectForKey:_current[@"deviceId"]]; }
    }
    _restartMatch = nil;
    _controllerName = nil;
    _controllerSpeed = 0;
    AsbUsbPort *owner = self.owner;
    @synchronized (owner) {
        _storage = (AsbUsbStorage){0};
        _current = nil;
        _passthrough = nil;
    }
    [owner storageChanged];
    if (_completion) {
        _completion(result);
        _completion = nil;
    }
}

- (void)disconnect {
    if (_closing) return;
    if (_device && (_storage.key.token || (_current && _terminated))) {
        _closing = YES;
        if (_storage.key.token) @synchronized (self.owner) {
            if (!asb_usb_returning(_storage.state)) _storage.state = USB_STORAGE_RELEASING;
        }
        dispatch_async(_ioQueue, ^{
            uint32_t status = ASB_OK;
            if (self->_restartMatch) {
                if (![self restartDevice:self->_current[@"deviceId"]]) status = ASB_USB_CAPTURE_FAILED;
            } else [self closeDeviceAfterReset:NO restoreDriver:NO];
            dispatch_async(usbQueue, ^{ [self finishDisconnect:status]; });
        });
        return;
    }
    if (_device) dispatch_sync(_ioQueue, ^{
        [self closeDeviceAfterReset:NO restoreDriver:self->_restartMatch != nil];
    });
    [self finishDisconnect:_path ? ASB_OK : ASB_USB_UNAVAILABLE];
}

- (BOOL)openDevice:(io_service_t)node options:(IOUSBHostObjectInitOptions)options {
    __weak AsbUsbConnection *weakSelf = self;
    dispatch_semaphore_t terminated = _terminated = _restartMatch && !self.attachingStorage ? dispatch_semaphore_create(0) : nil;
    _device = [[IOUSBHostDevice alloc] initWithIOService:node options:options
        queue:nil error:NULL interestHandler:^(IOUSBHostObject *sender, uint32_t type, void *argument) {
            if (type != kIOMessageServiceIsTerminated) return;
            if (terminated) dispatch_semaphore_signal(terminated);
            dispatch_async(usbQueue, ^{
                AsbUsbConnection *port = weakSelf;
                if (port && (!port.restartMatch || port.current) && port->_device == sender) [port disconnect];
            });
        }];
    return _device != nil;
}

- (BOOL)capture:(io_service_t)node storageInterface:(uint64_t *)entry {
    mach_timespec_t timeout = { 2, 0 };
    if (_device) {
        if (!IOObjectIsEqualTo(node, _device.ioService)) return NO;
    } else if (!deviceReady(node) || ![self openDevice:node options:IOUSBHostObjectInitOptionsDeviceCapture]) return NO;
    const uint8_t *descriptor = (const uint8_t *)_device.deviceDescriptor;
    const uint8_t *config = (const uint8_t *)[_device configurationDescriptorWithIndex:0 error:NULL];
    if (!config || !asb_usb_parse_config(&_config, descriptor, config, config[2] | (unsigned)config[3] << 8) ||
        (_restartMatch && (!_config.gip_out || _config.storage || IOServiceWaitQuiet(node, &timeout) != KERN_SUCCESS)) ||
        ![_device configureWithValue:_config.value matchInterfaces:NO error:NULL]) return NO;

    if (!_config.storage && IOServiceWaitQuiet(node, &timeout) != KERN_SUCCESS) return NO;
    return [self openInterfaces:entry];
}

- (BOOL)openInterfaces:(uint64_t *)entry {
    io_iterator_t children;
    if (IORegistryEntryGetChildIterator(_device.ioService, kIOServicePlane, &children) != KERN_SUCCESS) return NO;
    uint32_t opened = 0;
    io_service_t child;
    while ((child = IOIteratorNext(children))) {
        if (IOObjectConformsTo(child, "IOUSBHostInterface")) {
            if (entry && _config.storage && _config.configuration[4] == 1 &&
                IORegistryEntryGetRegistryEntryID(child, entry) == KERN_SUCCESS && *entry) {
                IOObjectRelease(child);
                IOObjectRelease(children);
                return YES;
            }
            IOUSBHostInterface *iface = [[IOUSBHostInterface alloc] initWithIOService:child options:0 queue:nil
                error:NULL interestHandler:nil];
            const IOUSBInterfaceDescriptor *desc = iface.interfaceDescriptor;
            if (desc && _config.interfaces[desc->bInterfaceNumber] && !_interfaces[desc->bInterfaceNumber]) {
                _interfaces[desc->bInterfaceNumber] = iface;
                ++opened;
            } else {
                [iface destroy];
            }
        }
        IOObjectRelease(child);
    }
    IOObjectRelease(children);
    return opened == _config.configuration[4] && [self openPipes:&_config interface:-1];
}

- (BOOL)openPipes:(const AsbUsbConfig *)config interface:(int)index {
    for (unsigned i = 2; i < ASB_USB_ENDPOINTS; i++) {
        if (!config->type[i] || (index >= 0 && config->owner[i] != index)) continue;
        _pipes[i] = [_interfaces[config->owner[i]] copyPipeWithAddress:asb_usb_address(i) error:NULL];
        if (!_pipes[i]) {
            for (unsigned j = 2; j < i; ++j)
                if (config->type[j] && (index < 0 || config->owner[j] == index)) _pipes[j] = nil;
            return NO;
        }
    }
    return YES;
}

static int selectInterface(void *context, const AsbUsbConfig *config, unsigned index) {
    AsbUsbConnection *port = (__bridge AsbUsbConnection *)context;
    IOUSBHostInterface *iface = port->_interfaces[index];
    if (!iface) return config->alternate[index] == 0;
    for (unsigned i = 2; i < ASB_USB_ENDPOINTS; ++i)
        if (port->_config.type[i] && port->_config.owner[i] == index && port->_pending[i].count) return 0;
    if (![iface selectAlternateSetting:config->alternate[index] error:NULL]) return 0;
    for (unsigned i = 2; i < ASB_USB_ENDPOINTS; ++i)
        if (port->_config.type[i] && port->_config.owner[i] == index) port->_pipes[i] = nil;
    if ([port openPipes:config interface:(int)index]) return 1;
    if (![iface selectAlternateSetting:port->_config.alternate[index] error:NULL] ||
        ![port openPipes:&port->_config interface:(int)index]) [port invalidate];
    return 0;
}

- (void)send:(NSData *)header payload:(NSData *)data length:(NSUInteger)length {
    dispatch_io_t channel = _channel;
    if (!channel) return;
    NSUInteger size = header.length + (length ? data.length : 0);
    if (length > data.length || size > 8 * ASB_USB_MAX_TRANSFER - _queued) {
        [self invalidate];
        return;
    }
    _queued += size;
    dispatch_data_t output = dispatch_data_create(header.bytes, header.length, _ioQueue, ^{ (void)header; });
    if (length) {
        dispatch_data_t payload = dispatch_data_create(data.bytes, length, _ioQueue, ^{ (void)data; });
        output = dispatch_data_create_concat(output, payload);
    }
    dispatch_io_write(channel, 0, output, _ioQueue, ^(bool done, dispatch_data_t remainder, int error) {
        if (channel != self->_channel) return;
        if (error) [self invalidate];
        else if (done) self->_queued -= size;
    });
}

- (uint32_t)connect:(NSString *)deviceId ejectMedia:(uint64_t *)media {
    uint64_t entry = strtoull(deviceId.UTF8String + 4, NULL, 16);
    io_service_t node;
    BOOL isStorage = NO, gip = NO, emptyReader = NO;
    unsigned speed = 0;
    NSString *name;
    if (_restartMatch) {
        node = _device.ioService;
        uint64_t current;
        if (!node || !_controllerName || IORegistryEntryGetRegistryEntryID(node, &current) != KERN_SUCCESS ||
            current != entry || IOObjectRetain(node) != KERN_SUCCESS) return ASB_USB_UNAVAILABLE;
        name = _controllerName;
        speed = _controllerSpeed;
    } else {
        node = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry));
        if (!node) return ASB_USB_UNAVAILABLE;
        NSDictionary *item = IOObjectConformsTo(node, "IOUSBHostDevice") ?
            selection(node, !_path, &isStorage, &gip, &speed, media, &emptyReader) : nil;
        if (![item[@"deviceId"] isEqual:deviceId]) {
            IOObjectRelease(node);
            return ASB_USB_UNAVAILABLE;
        }
        name = item[@"name"];
    }

    if (_path && !_ioQueue) _ioQueue = dispatch_queue_create("app.appsandbox.usb.io", DISPATCH_QUEUE_SERIAL);
    uint16_t vendor = [property(node, @"idVendor") unsignedShortValue];
    uint16_t product = [property(node, @"idProduct") unsignedShortValue];
    self.attachingStorage = isStorage;
    if (_path && media && ((!isStorage && gip) || (emptyReader && self.owner.storageOnline))) {
        NSNumber *location = property(node, @"locationID");
        NSString *serial = property(node, @"USB Serial Number");
        if (location && [serial isKindOfClass:NSString.class] && serial.length) {
            if (gip && !isStorage) {
                _controllerName = name;
                _controllerSpeed = speed;
            }
            _restartMatch = @{@"IOProviderClass":@"IOUSBHostDevice", @"IOPropertyMatch":@{
                @"idVendor":@(vendor), @"idProduct":@(product), @"locationID":location, @"USB Serial Number":serial}};
            IOObjectRelease(node);
            return ASB_OK;
        }
    }
    if (media && *media) {
        IOObjectRelease(node);
        return self.owner.storageOnline ? ASB_OK : ASB_USB_AGENT_REQUIRED;
    }
    uint32_t result = isStorage && !self.owner.storageOnline ? ASB_USB_AGENT_REQUIRED :
        _path ? [self connectSocket:node speed:speed] : ASB_OK;
    IOObjectRelease(node);
    if (result) return result;
    isStorage |= _config.storage;
    if (isStorage && !self.owner.storageOnline) {
        [self disconnect];
        return ASB_USB_AGENT_REQUIRED;
    }
    @synchronized (self.owner) {
        static uint32_t serial;
        if (isStorage) _storage.key = (UsbStorageKey){++serial, vendor, product};
        _current = @{@"deviceId":deviceId, @"name":name, @"storage":@(isStorage)};
    }
    @synchronized (claimed) { claimed[deviceId] = self; }
    return ASB_OK;
}

- (uint32_t)connectSocket:(io_service_t)node speed:(unsigned)speed {
    struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_len = sizeof(address) };
    strlcpy(address.sun_path, _path.fileSystemRepresentation, sizeof(address.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct timeval timeout = { 2, 0 };
    int enabled = 1;
    uint32_t request[10];
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        connect(fd, (struct sockaddr *)&address, sizeof(address)) ||
        recv(fd, request, sizeof(request), MSG_WAITALL) != sizeof(request) ||
        ntohl(request[0]) != UsbImport || request[1] || memcmp(request + 2, "asb", 4)) {
        if (fd >= 0) close(fd);
        return ASB_NOT_READY;
    }
    uint64_t entry = 0;
    BOOL directStorage = !memcmp(request + 9, "USB1", 4);
    if (![self capture:node storageInterface:directStorage ? &entry : NULL]) {
        close(fd);
        [self disconnect];
        return ASB_USB_CAPTURE_FAILED;
    }

    if (_config.storage) {
        int capacity = ASB_USB_MAX_TRANSFER + UsbHeader;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity));
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity));
    }
    dispatch_io_t channel = dispatch_io_create(DISPATCH_IO_STREAM, fd, _ioQueue, ^(int error) { close(fd); });
    if (!channel) {
        [self disconnect];
        return ASB_NOT_READY;
    }
    NSMutableData *import = [NSMutableData dataWithLength:320];
    uint32_t *words = import.mutableBytes;
    words[0] = htonl(UsbImported);
    if (entry) snprintf((char *)(words + 2), 256, "/IOUSBHostInterface/%016llx", entry);
    else memcpy(words + 2, "/usb/1-1", 9);
    memcpy(words + 66, "asb", 4);
    words[74] = htonl(1);
    words[75] = htonl(1);
    words[76] = htonl(speed);
    const uint8_t *d = _config.descriptor;
    uint8_t *fields = (uint8_t *)(words + 77);
    for (unsigned i = 0; i < 6; i++) fields[i] = d[8 + (i ^ 1)];
    memcpy(fields + 6, d + 4, 3);
    fields[9] = _config.value;
    fields[10] = d[17];
    fields[11] = _config.configuration[4];
    _configuringUntil = asb_usb_now_ms() + ASB_USB_CONFIGURE_MS;
    dispatch_async(_ioQueue, ^{
        self->_started = NO;
        self->_channel = channel;
        [self send:import payload:nil length:0];
        if (entry) {
            [self readBytes:sizeof(uint32_t) completion:^(NSMutableData *response) {
                uint32_t direct = ntohl(*(const uint32_t *)response.bytes);
                if (direct > 1 || (!direct && ![self openInterfaces:NULL])) [self invalidate];
                else [self readHeader];
            }];
        } else {
            [self readHeader];
        }
    });
    return ASB_OK;
}

- (void)reply:(uint32_t)seq status:(int32_t)status data:(NSData *)data length:(NSUInteger)length
    isoLength:(uint32_t)isoLength {
    NSMutableData *response = [NSMutableData dataWithLength:UsbHeader];
    uint32_t *h = response.mutableBytes;
    h[0] = htonl(UsbCompleted);
    h[1] = htonl(seq);
    h[5] = htonl(status);
    h[6] = htonl((uint32_t)length);
    if (isoLength) {
        h[8] = htonl(1);
        h[9] = htonl(status != 0);
        uint32_t descriptor[] = { 0, htonl(isoLength), htonl((uint32_t)length), htonl(status) };
        if (data && length) [response appendBytes:data.bytes length:length];
        [response appendBytes:descriptor length:sizeof(descriptor)];
        [self send:response payload:nil length:0];
    } else {
        [self send:response payload:data length:data ? length : 0];
    }
}

- (void)unlink:(uint32_t)seq target:(uint32_t)target {
    uint32_t reply[12] = { htonl(UsbUnlinked), htonl(seq) };
    for (unsigned i = 1; target && i < ASB_USB_ENDPOINTS; i++) {
        if (![_pending[i] containsIndex:target]) continue;
        [_pending[i] removeIndex:target];
        if (i == 1) [_device abortDeviceRequestsWithOption:IOUSBHostAbortOptionSynchronous error:NULL];
        else if (!_pending[i].count) [_pipes[i] abortWithOption:IOUSBHostAbortOptionSynchronous error:NULL];
        reply[5] = htonl((uint32_t)-104);
        break;
    }
    [self send:[NSData dataWithBytes:reply length:sizeof(reply)] payload:nil length:0];
}

- (void)submit:(const uint32_t *)header data:(NSMutableData *)data {
    uint32_t seq = ntohl(header[1]), endpoint = ntohl(header[4]);
    BOOL input = header[3] != 0;
    unsigned ep = endpoint ? endpoint * 2 + input : 1;
    AsbUsbSetup setup;
    memcpy(&setup, header + 10, sizeof(setup));
    uint32_t isoLength = ntohl(header[8]) == 1 ? ntohl(header[6]) : 0;
    if (_pending[ep].count >= (isoLength ? UsbIsoDepth : 1) || [_pending[ep] containsIndex:seq] ||
        (endpoint && !_pipes[ep]) || (isoLength && !asb_usb_endpoint_active(&_config, ep, 1)) ||
        (!endpoint && !!(setup.type & 128) != input)) {
        [self reply:seq status:-32 data:nil length:0 isoLength:isoLength];
        return;
    }
    if (!isoLength) {
        unsigned actual;
        int result = asb_usb_prepare_transfer(&_config, ep, setup, data.mutableBytes, (unsigned)data.length,
                                              &actual, selectInterface, (__bridge void *)self);
        if (result == ASB_USB_CLEAR_HALT) {
            IOUSBHostPipe *pipe = _pipes[asb_usb_endpoint((uint8_t)setup.index)];
            result = [pipe clearStallWithError:NULL] ? ASB_USB_COMPLETE : ASB_USB_STALL;
        }
        if (result != ASB_USB_FORWARD) {
            [self reply:seq status:result == ASB_USB_COMPLETE ? 0 : -32 data:input ? data : nil length:actual isoLength:0];
            return;
        }
    }

    if (!_pending[ep]) _pending[ep] = [NSMutableIndexSet indexSet];
    [_pending[ep] addIndex:seq];
    __weak AsbUsbConnection *weakSelf = self;
    dispatch_io_t channel = _channel;
    dispatch_queue_t queue = _ioQueue;
    IOUSBHostCompletionHandler completion = ^(IOReturn status, NSUInteger actual) {
        dispatch_async(queue, ^{
            AsbUsbConnection *port = weakSelf;
            if (!port || port->_channel != channel || ![port->_pending[ep] containsIndex:seq]) return;
            [port->_pending[ep] removeIndex:seq];
            if (status == kIOReturnNoDevice || status == kIOReturnNotAttached) {
                [port invalidate];
            } else {
                BOOL stall = status == kIOUSBPipeStalled || status == kUSBHostReturnPipeStalled ||
                             status == kIOReturnUnsupported;
                int32_t result = status == kIOReturnSuccess && actual <= data.length ? 0 : stall ? -32 : -5;
                [port reply:seq status:result data:input ? data : nil length:result ? 0 : actual isoLength:isoLength];
            }
        });
    };
    BOOL queued;
    NSError *error = nil;
    if (isoLength) {
        NSMutableData *storage = [NSMutableData dataWithLength:sizeof(IOUSBHostIsochronousTransaction)];
        IOUSBHostIsochronousTransaction *transaction = storage.mutableBytes;
        transaction->requestCount = isoLength;
        queued = [_pipes[ep] enqueueIORequestWithData:data transactionList:transaction transactionListCount:1
            firstFrameNumber:0 options:0 error:&error
            completionHandler:^(IOReturn status, IOUSBHostIsochronousTransaction *result) {
                (void)storage;
                if (!result) completion(status ?: kIOReturnError, 0);
                else completion(status ?: result->status, result->completeCount);
            }];
    } else if (endpoint) {
        queued = [_pipes[ep] enqueueIORequestWithData:data completionTimeout:0 error:&error completionHandler:completion];
    } else {
        IOUSBDeviceRequest request;
        memcpy(&request, &setup, sizeof(setup));
        queued = [_device enqueueDeviceRequest:request data:data.length ? data : nil
            completionTimeout:IOUSBHostDefaultControlCompletionTimeout error:&error completionHandler:completion];
    }
    if (!queued) completion(error.code ? (IOReturn)error.code : kIOReturnError, 0);
    else if (endpoint && !_started) {
        _started = YES;
        IOUSBHostDevice *device = _device;
        dispatch_async(usbQueue, ^{
            if (self->_device != device) return;
            self->_configuringUntil = 0;
            if (self->_completion) [self disconnect];
        });
    }
}

- (void)readBytes:(NSUInteger)length completion:(void (^)(NSMutableData *))completion {
    dispatch_io_t channel = _channel;
    if (!channel) return;
    NSMutableData *bytes = [NSMutableData dataWithCapacity:length];
    dispatch_io_read(channel, 0, length, _ioQueue, ^(bool done, dispatch_data_t data, int error) {
        if (self->_channel != channel) return;
        if (data) dispatch_data_apply(data, ^bool(dispatch_data_t region, size_t offset, const void *buffer, size_t size) {
            [bytes appendBytes:buffer length:size];
            return true;
        });
        if (error || (done && bytes.length != length)) [self invalidate];
        else if (done) completion(bytes);
    });
}

- (void)readHeader {
    [self readBytes:UsbHeader completion:^(NSMutableData *header) {
        const uint32_t *h = header.bytes;
        uint32_t command = ntohl(h[0]), seq = ntohl(h[1]), length = ntohl(h[6]);
        BOOL iso = ntohl(h[8]) == 1;
        if (ntohl(h[2]) != UsbDevice || !seq) {
            [self invalidate];
            return;
        }
        if (command == UsbUnlink) {
            [self unlink:seq target:ntohl(h[5])];
        } else if (command != UsbSubmit || ntohl(h[3]) > 1 || ntohl(h[4]) > 15 ||
                   length > ASB_USB_MAX_TRANSFER || (!iso && h[8] && h[8] != UINT32_MAX) ||
                   (iso && (!h[4] || !length || length > UINT16_MAX || ntohl(h[5]) != UsbIsoAsap))) {
            [self invalidate];
            return;
        } else if (iso || (!h[3] && length)) {
            NSUInteger payload = h[3] ? 0 : length;
            [self readBytes:payload + (iso ? UsbIsoDescriptor : 0) completion:^(NSMutableData *data) {
                if (iso) {
                    uint32_t descriptor[4];
                    [data getBytes:descriptor range:NSMakeRange(payload, sizeof(descriptor))];
                    if (descriptor[0] || ntohl(descriptor[1]) != length || descriptor[2] || descriptor[3]) {
                        [self invalidate];
                        return;
                    }
                    data.length = payload;
                    if (!payload) data.length = length;
                }
                [self submit:header.bytes data:data];
                [self readHeader];
            }];
            return;
        } else {
            [self submit:h data:[NSMutableData dataWithLength:length]];
        }
        [self readHeader];
    }];
}

@end
