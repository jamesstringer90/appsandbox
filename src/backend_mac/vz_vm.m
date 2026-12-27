#import "vz_vm.h"
#import "vm_dir.h"
#import "vz_network.h"
#import "usb_device.h"

@interface VzVm () <VZVirtualMachineDelegate>
@property (nonatomic, strong, readwrite) VZVirtualMachine *machine;
@property (nonatomic, strong, readwrite, nullable) AsbUsbPort *usb;
@property (nonatomic, strong, readwrite) NSString *name;
@end

static BOOL g_no_audio = NO;

void vz_vm_set_no_audio(BOOL no_audio) { g_no_audio = no_audio; }

static VZVirtioSoundDeviceConfiguration *BuildAudio(void) {
    VZVirtioSoundDeviceConfiguration *audio = [[VZVirtioSoundDeviceConfiguration alloc] init];
    VZVirtioSoundDeviceOutputStreamConfiguration *output =
        [[VZVirtioSoundDeviceOutputStreamConfiguration alloc] init];
    output.sink = [[VZHostAudioOutputStreamSink alloc] init];
    audio.streams = @[output];
    return audio;
}

static VZMacGraphicsDeviceConfiguration *BuildGraphics(void) {
    VZMacGraphicsDeviceConfiguration *gfx = [[VZMacGraphicsDeviceConfiguration alloc] init];
    gfx.displays = @[[[VZMacGraphicsDisplayConfiguration alloc]
                          initWithWidthInPixels:2560
                                 heightInPixels:1600
                                  pixelsPerInch:144]];
    return gfx;
}

@implementation VzVm

- (void)dealloc {
    [_usb stop];
    if (_machine) {
        [_machine removeObserver:self forKeyPath:@"state"];
    }
}

- (void)setupObservation {
    _machine.delegate = self;
    [_machine addObserver:self
               forKeyPath:@"state"
                  options:NSKeyValueObservingOptionNew
                  context:NULL];
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey,id> *)change
                       context:(void *)context {
    (void)object; (void)change; (void)context;
    if (![keyPath isEqualToString:@"state"]) return;
    VzVmStateChangeBlock block = self.onStateChange;
    if (block) {
        dispatch_async(dispatch_get_main_queue(), ^{
            block(self.machine.state);
        });
    }
}

#pragma mark - VZVirtualMachineDelegate

- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine {
    (void)virtualMachine;
    VzVmStateChangeBlock block = self.onStateChange;
    if (block) {
        dispatch_async(dispatch_get_main_queue(), ^{
            block(VZVirtualMachineStateStopped);
        });
    }
}

- (void)virtualMachine:(VZVirtualMachine *)virtualMachine
    didStopWithError:(NSError *)error {
    (void)virtualMachine; (void)error;
    VzVmStateChangeBlock block = self.onStateChange;
    if (block) {
        dispatch_async(dispatch_get_main_queue(), ^{
            block(VZVirtualMachineStateStopped);
        });
    }
}

+ (VZVirtualMachineConfiguration *)buildInstallConfigurationForName:(NSString *)name
                                                      hardwareModel:(VZMacHardwareModel *)hardwareModel
                                                   auxiliaryStorage:(VZMacAuxiliaryStorage *)aux
                                                  machineIdentifier:(VZMacMachineIdentifier *)machineId
                                                              ramMb:(int)ramMb
                                                           cpuCount:(int)cpuCount
                                                         macAddress:(VZMACAddress *)macAddress
                                                              error:(NSError **)error {
    VZVirtualMachineConfiguration *config = [[VZVirtualMachineConfiguration alloc] init];

    config.CPUCount = (NSUInteger)MAX(cpuCount, 1);
    config.memorySize = (uint64_t)ramMb * 1024ULL * 1024ULL;

    VZMacPlatformConfiguration *platform = [[VZMacPlatformConfiguration alloc] init];
    platform.hardwareModel = hardwareModel;
    platform.auxiliaryStorage = aux;
    platform.machineIdentifier = machineId;
    config.platform = platform;

    config.bootLoader = [[VZMacOSBootLoader alloc] init];

    NSURL *diskURL = [VmDir diskImageURLFor:name];
    VZDiskImageStorageDeviceAttachment *att =
        [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:diskURL
                                                       readOnly:NO
                                                          error:error];
    if (!att) return nil;
    config.storageDevices = @[[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:att]];

    config.graphicsDevices = @[BuildGraphics()];
    VZVirtioNetworkDeviceConfiguration *network = [VzNetwork natConfigurationWithMACAddress:macAddress error:error];
    if (!network) return nil;
    config.networkDevices = @[network];
    config.pointingDevices = @[[[VZMacTrackpadConfiguration alloc] init],
                                [[VZUSBScreenCoordinatePointingDeviceConfiguration alloc] init]];
    config.keyboards = @[[[VZUSBKeyboardConfiguration alloc] init]];
    config.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];

    if (![config validateWithError:error]) return nil;
    return config;
}

+ (VzVm *)loadVmNamed:(NSString *)name
             halAudio:(BOOL)halAudio
                  usb:(BOOL)usb
                ramMb:(int)ramMb
             cpuCores:(int)cpuCores
           macAddress:(VZMACAddress *)macAddress
                error:(NSError **)error {
    NSData *hwData = [NSData dataWithContentsOfURL:[VmDir hardwareModelURLFor:name]];
    NSData *midData = [NSData dataWithContentsOfURL:[VmDir machineIdentifierURLFor:name]];
    if (!hwData || !midData) {
        if (error) *error = [NSError errorWithDomain:@"VzVm" code:1
                                              userInfo:@{NSLocalizedDescriptionKey:
                                                            @"Missing hardware model or machine identifier"}];
        return nil;
    }

    VZMacHardwareModel *hw = [[VZMacHardwareModel alloc] initWithDataRepresentation:hwData];
    VZMacMachineIdentifier *mid = [[VZMacMachineIdentifier alloc] initWithDataRepresentation:midData];
    if (!hw || !hw.supported || !mid) {
        if (error) *error = [NSError errorWithDomain:@"VzVm" code:2
                                              userInfo:@{NSLocalizedDescriptionKey:
                                                            @"Unsupported hardware model on this host"}];
        return nil;
    }

    VZMacAuxiliaryStorage *aux = [[VZMacAuxiliaryStorage alloc]
                                    initWithURL:[VmDir auxiliaryStorageURLFor:name]];

    VZMacPlatformConfiguration *platform = [[VZMacPlatformConfiguration alloc] init];
    platform.hardwareModel = hw;
    platform.machineIdentifier = mid;
    platform.auxiliaryStorage = aux;

    VZDiskImageStorageDeviceAttachment *att =
        [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:[VmDir diskImageURLFor:name]
                                                       readOnly:NO
                                                          error:error];
    if (!att) return nil;

    if (ramMb <= 0) ramMb = 8192;
    if (cpuCores <= 0) cpuCores = 4;

    VZVirtualMachineConfiguration *config = [[VZVirtualMachineConfiguration alloc] init];
    config.CPUCount = (NSUInteger)cpuCores;
    config.memorySize = (uint64_t)ramMb * 1024ULL * 1024ULL;
    config.platform = platform;
    config.bootLoader = [[VZMacOSBootLoader alloc] init];
    config.storageDevices = @[[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:att]];
    config.graphicsDevices = @[BuildGraphics()];
    VZVirtioNetworkDeviceConfiguration *network = [VzNetwork natConfigurationWithMACAddress:macAddress error:error];
    if (!network) return nil;
    config.networkDevices = @[network];
    config.pointingDevices = @[[[VZMacTrackpadConfiguration alloc] init],
                                [[VZUSBScreenCoordinatePointingDeviceConfiguration alloc] init]];
    config.keyboards = @[[[VZUSBKeyboardConfiguration alloc] init]];
    config.audioDevices = (g_no_audio || halAudio) ? @[] : @[BuildAudio()];
    config.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];

    if (usb) config.usbControllers = @[[[VZXHCIControllerConfiguration alloc] init]];
    if (![config validateWithError:usb ? NULL : error]) {
        if (!usb) return nil;
        config.usbControllers = @[];
        if (![config validateWithError:error]) return nil;
    }

    VzVm *vm = [[VzVm alloc] init];
    vm.name = name;
    vm.machine = [[VZVirtualMachine alloc] initWithConfiguration:config];
    VZUSBController *controller = vm.machine.usbControllers.firstObject;
    if (usb && controller) vm.usb = [[AsbUsbPort alloc] initWithController:controller];
    [vm setupObservation];
    return vm;
}

- (void)startWithOptions:(VZMacOSVirtualMachineStartOptions *)options
             completion:(void (^)(NSError * _Nullable))completion {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.machine startWithOptions:options completionHandler:^(NSError * _Nullable err) {
            if (completion) completion(err);
        }];
    });
}

- (void)stopWithCompletion:(void (^)(NSError * _Nullable))completion {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.machine stopWithCompletionHandler:^(NSError * _Nullable err) {
            if (completion) completion(err);
        }];
    });
}

- (void)requestStopWithCompletion:(void (^)(NSError * _Nullable))completion {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSError *err = nil;
        BOOL ok = [self.machine requestStopWithError:&err];
        if (completion) completion(ok ? nil : err);
    });
}

@end
