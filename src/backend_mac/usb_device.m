#import "usb_device.h"
#import <AccessoryAccess/AccessoryAccess.h>
#import <Virtualization/Virtualization.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOUSBHost/IOUSBHost.h>
#include "usb_transfer.h"
#include "api_operations.h"
#include "../../tools/transport/asb_automation.h"
#include <arpa/inet.h>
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
- (uint32_t)connect:(NSString *)deviceId;
- (void)returnStorage;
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

static NSDictionary *selection(io_service_t node, BOOL assigned, BOOL *storage, unsigned *speed) {
    uint64_t entry;
    if (IORegistryEntryGetRegistryEntryID(node, &entry) != KERN_SUCCESS) return nil;
    NSString *identifier = deviceIdentifier(entry);
    AAUSBAccessory *accessory;
    @synchronized (claimed) {
        accessory = accessories.devices[identifier];
        if (claimed[identifier] || assigned != (accessory != nil)) return nil;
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
    NSUInteger disks = 0;
    NSString *diskName = nil;
    io_service_t child;
    while (!excluded && (child = IOIteratorNext(children))) {
        BOOL interface = IOObjectConformsTo(child, "IOUSBHostInterface");
        unsigned cls = interface ? [property(child, @"bInterfaceClass") unsignedIntValue] : 0;
        BOOL media = IOObjectConformsTo(child, "IOMedia");
        if (IOObjectConformsTo(child, "IOBlockStorageDevice") && ++disks == 1) {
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
        excluded = IOObjectConformsTo(child, "IONetworkController") ||
                   IOObjectConformsTo(child, "IONetworkInterface") ||
                   IOObjectConformsTo(child, "IOUserNetworkEthernet") ||
                   (media && [property(child, @"Leaf") boolValue] && [property(child, @"Open") boolValue]) ||
                   (interface && asb_usb_excluded(cls,
                                     [property(child, @"bInterfaceSubClass") unsignedIntValue],
                                     [property(child, @"bInterfaceProtocol") unsignedIntValue]));
        IOObjectRelease(child);
    }
    BOOL valid = IOIteratorIsValid(children);
    IOObjectRelease(children);
    if (excluded || !valid) return nil;
    if (disks == 1 && diskName.length) name = diskName;
    if (storage) *storage = massStorage;
    return @{@"deviceId":identifier, @"name":[NSString stringWithFormat:@"%@ (%04X:%04X)",
        name, vendor.unsignedShortValue, product.unsignedShortValue]};
}

static NSArray *availableDevices(BOOL assigned) {
    NSMutableArray *result = [NSMutableArray array];
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &it) == KERN_SUCCESS) {
        io_service_t node;
        while ((node = IOIteratorNext(it))) {
            NSDictionary *item = selection(node, assigned, NULL, NULL);
            if (item) [result addObject:item];
            IOObjectRelease(node);
        }
        IOObjectRelease(it);
    }
    return result;
}

@interface AsbUsbPort () <VZUSBControllerDelegate>
@property (atomic) BOOL attachingStorage;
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
            @"-device", [NSString stringWithFormat:@"usb-ip,bus=usb.0,port=%u,chardev=usbhost%u,busid=1-1", i + 4, i]]];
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
        if (self.attachingStorage) return YES;
        for (AsbUsbConnection *port in _connections)
            if (port->_storage.key.token) return YES;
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
    if ((connected || deviceId) && (![deviceId isKindOfClass:NSString.class] || deviceId.length != 20 ||
        ![deviceId hasPrefix:@"usb-"] || !deviceId.UTF8String ||
        strspn(deviceId.UTF8String + 4, "0123456789abcdef") != 16))
        return ASB_INVALID;
    if (_controller && NSThread.isMainThread) return ASB_BUSY;
    __block uint32_t result = ASB_OK;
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
        AsbUsbConnection *selected = nil;
        for (AsbUsbConnection *port in self->_connections) {
            if (connected) {
                if (port.current) continue;
                selected = port;
                break;
            }
            if (!port.current || (deviceId && ![port.current[@"deviceId"] isEqual:deviceId])) continue;
            if (selected) {
                result = ASB_INVALID;
                return;
            }
            selected = port;
        }
        if (!selected) {
            result = connected ? ASB_BUSY : deviceId ? ASB_USB_UNAVAILABLE : ASB_OK;
            return;
        }
        if (selected.changing) {
            result = ASB_BUSY;
            return;
        }
        if (connected) {
            result = [selected connect:deviceId];
            self.attachingStorage = NO;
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
        if (self->_controller) {
            finished = dispatch_semaphore_create(0);
            pending = YES;
            __weak AsbUsbConnection *port = selected;
            [selected changeController:self->_controller accessory:connected ? accessories.devices[deviceId] : nil
                completion:^(uint32_t status) {
                    if (!pending) {
                        if (connected && !status) [port changeController:nil accessory:nil completion:nil];
                        return;
                    }
                    pending = NO;
                    result = status;
                    dispatch_semaphore_signal(finished);
                }];
        } else if (!connected) {
            [selected disconnect];
        }
    });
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
            [port disconnect];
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
    IOUSBHostInterface *_interfaces[ASB_USB_INTERFACES];
    IOUSBHostPipe *_pipes[ASB_USB_ENDPOINTS];
    AsbUsbConfig _config;
    dispatch_queue_t _ioQueue;
    dispatch_io_t _channel;
    NSMutableIndexSet *_pending[ASB_USB_ENDPOINTS];
    NSUInteger _queued;
    BOOL _closing;
    void (^_completion)(uint32_t);
}

- (BOOL)changing {
    return _closing || _completion != nil;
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

- (void)closeDevice {
    [self closeChannel];
    for (unsigned i = 0; i < ASB_USB_ENDPOINTS; i++) {
        _pending[i] = nil;
        _pipes[i] = nil;
    }
    for (unsigned i = 0; i < ASB_USB_INTERFACES; i++) {
        [_interfaces[i] destroy];
        _interfaces[i] = nil;
    }
    [_device destroy];
}

- (void)finishDisconnect {
    _device = nil;
    _closing = NO;
    if (_current) {
        @synchronized (claimed) { [claimed removeObjectForKey:_current[@"deviceId"]]; }
    }
    AsbUsbPort *owner = self.owner;
    @synchronized (owner) {
        _storage = (AsbUsbStorage){0};
        _current = nil;
        _passthrough = nil;
    }
    [owner storageChanged];
    if (_completion) {
        _completion(ASB_USB_UNAVAILABLE);
        _completion = nil;
    }
}

- (void)disconnect {
    if (_closing) return;
    if (_device && _storage.key.token) {
        _closing = YES;
        @synchronized (self.owner) {
            if (!asb_usb_returning(_storage.state)) _storage.state = USB_STORAGE_RELEASING;
        }
        dispatch_async(_ioQueue, ^{
            [self closeDevice];
            dispatch_async(usbQueue, ^{ [self finishDisconnect]; });
        });
        return;
    }
    if (_device) dispatch_sync(_ioQueue, ^{ [self closeDevice]; });
    [self finishDisconnect];
}

- (BOOL)capture:(io_service_t)node {
    __weak AsbUsbConnection *weakSelf = self;
    _device = [[IOUSBHostDevice alloc] initWithIOService:node options:IOUSBHostObjectInitOptionsDeviceCapture
        queue:nil error:NULL interestHandler:^(IOUSBHostObject *sender, uint32_t type, void *argument) {
            if (type == kIOMessageServiceIsTerminated) dispatch_async(usbQueue, ^{
                AsbUsbConnection *port = weakSelf;
                if (port && port->_device == sender) [port disconnect];
            });
        }];
    if (!_device) return NO;
    const uint8_t *descriptor = (const uint8_t *)_device.deviceDescriptor;
    const uint8_t *config = (const uint8_t *)[_device configurationDescriptorWithIndex:0 error:NULL];
    if (!config || !asb_usb_parse_config(&_config, descriptor, config, config[2] | (unsigned)config[3] << 8) ||
        ![_device configureWithValue:_config.value matchInterfaces:NO error:NULL]) return NO;

    io_iterator_t children;
    if (IORegistryEntryGetChildIterator(_device.ioService, kIOServicePlane, &children) != KERN_SUCCESS) return NO;
    uint32_t opened = 0;
    io_service_t child;
    while ((child = IOIteratorNext(children))) {
        if (IOObjectConformsTo(child, "IOUSBHostInterface")) {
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
    return opened == config[4] && [self openPipes:&_config interface:-1];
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

- (uint32_t)connect:(NSString *)deviceId {
    uint64_t entry = strtoull(deviceId.UTF8String + 4, NULL, 16);
    io_service_t node = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry));
    if (!node) return ASB_USB_UNAVAILABLE;
    BOOL isStorage = NO;
    unsigned speed = 0;
    NSDictionary *item = IOObjectConformsTo(node, "IOUSBHostDevice") ? selection(node, !_path, &isStorage, &speed) : nil;
    if (![item[@"deviceId"] isEqual:deviceId]) {
        IOObjectRelease(node);
        return ASB_USB_UNAVAILABLE;
    }

    uint16_t vendor = [property(node, @"idVendor") unsignedShortValue];
    uint16_t product = [property(node, @"idProduct") unsignedShortValue];
    self.owner.attachingStorage = isStorage;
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
        _current = @{@"deviceId":deviceId, @"name":item[@"name"], @"storage":@(isStorage)};
    }
    @synchronized (claimed) { claimed[deviceId] = self; }
    return ASB_OK;
}

- (uint32_t)connectSocket:(io_service_t)node speed:(unsigned)speed {
    if (!_ioQueue) _ioQueue = dispatch_queue_create("app.appsandbox.usb.io", DISPATCH_QUEUE_SERIAL);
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
        ntohl(request[0]) != UsbImport || request[1] || memcmp(request + 2, "1-1", 4)) {
        if (fd >= 0) close(fd);
        return ASB_NOT_READY;
    }
    if (![self capture:node]) {
        close(fd);
        [self disconnect];
        return ASB_USB_CAPTURE_FAILED;
    }

    dispatch_io_t channel = dispatch_io_create(DISPATCH_IO_STREAM, fd, _ioQueue, ^(int error) { close(fd); });
    if (!channel) {
        [self disconnect];
        return ASB_NOT_READY;
    }
    NSMutableData *import = [NSMutableData dataWithLength:320];
    uint32_t *words = import.mutableBytes;
    words[0] = htonl(UsbImported);
    memcpy(words + 2, "/usb/1-1", 9);
    memcpy(words + 66, "1-1", 4);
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
    dispatch_async(_ioQueue, ^{
        self->_channel = channel;
        [self send:import payload:nil length:0];
        [self readHeader];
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
        if (i == 1) [_device abortDeviceRequestsWithOption:IOUSBHostAbortOptionAsynchronous error:NULL];
        else if (!_pending[i].count) [_pipes[i] abortWithOption:IOUSBHostAbortOptionAsynchronous error:NULL];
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
        (endpoint && (!_config.active || !_config.type[ep] || !_pipes[ep] || (_config.type[ep] == 1) != (isoLength != 0))) ||
        (!endpoint && (setup.length != data.length || !!(setup.type & 128) != input))) {
        [self reply:seq status:-32 data:nil length:0 isoLength:isoLength];
        return;
    }
    if (!endpoint) {
        unsigned actual;
        int result = asb_usb_control(&_config, setup, data.mutableBytes, &actual, selectInterface, (__bridge void *)self);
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
            if (status == kIOReturnNoDevice || status == kIOReturnNotAttached || actual > data.length) {
                [port invalidate];
            } else {
                [port reply:seq status:status == kIOReturnSuccess ? 0 : -32
                       data:input ? data : nil length:status == kIOReturnSuccess ? actual : 0 isoLength:isoLength];
            }
        });
    };
    BOOL queued;
    if (isoLength) {
        NSMutableData *storage = [NSMutableData dataWithLength:sizeof(IOUSBHostIsochronousTransaction)];
        IOUSBHostIsochronousTransaction *transaction = storage.mutableBytes;
        transaction->requestCount = isoLength;
        queued = [_pipes[ep] enqueueIORequestWithData:data transactionList:transaction transactionListCount:1
            firstFrameNumber:0 options:0 error:NULL
            completionHandler:^(IOReturn status, IOUSBHostIsochronousTransaction *result) {
                (void)storage;
                if (!result) completion(status ?: kIOReturnError, 0);
                else completion(status ?: result->status, result->completeCount);
            }];
    } else if (endpoint) {
        if (!input) asb_usb_prepare_output(&_config, ep, data.mutableBytes, (unsigned)data.length);
        queued = [_pipes[ep] enqueueIORequestWithData:data completionTimeout:0 error:NULL completionHandler:completion];
    } else {
        IOUSBDeviceRequest request;
        memcpy(&request, &setup, sizeof(setup));
        queued = [_device enqueueDeviceRequest:request data:data.length ? data : nil
            completionTimeout:IOUSBHostDefaultControlCompletionTimeout error:NULL completionHandler:completion];
    }
    if (!queued) {
        [_pending[ep] removeIndex:seq];
        [self reply:seq status:-32 data:nil length:0 isoLength:isoLength];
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
