#import "qemu_vm.h"
#import "vm_dir.h"
#import "asb_ivshmem_transport.h"
#import "asb_network_mac.h"
#import "usb_device.h"
#import "iso_patch_mac.h"
#import "host_info.h"

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "../../tools/transport/standard-surface.h"
#include "../../tools/transport/asb-gpu-host-readiness.h"
#include "../../tools/transport/asb_shm_layout.h"   /* asb_shm_publish + region sizing */

static uint64_t metalPoolBytes(uint64_t dedicated, uint64_t ram, uint32_t *slots) {
    uint32_t count, data;
    const uint64_t limit = ASB_GPUPV_MMIO_SIZE - ASB_GPUPV_MMIO_RESERVE_BYTES;
    if (!asb_surface_pool_capacity(dedicated, ram, &count, &data) ||
        data > limit || dedicated > limit - data)
        return 0;
    if (slots) *slots = count;
    const uint64_t local = dedicated + data;
    return local + MIN(ram, limit - local);
}

@interface QemuVm ()
@property (nonatomic, copy)   NSString *name;
@property (nonatomic, strong) NSURL *vmDir;
@property (nonatomic, assign) int ramMb;
@property (nonatomic, assign) int cpuCores;
@property (nonatomic, copy) NSString *macAddress;
@property (nonatomic, assign) QemuStorageController storageController;
@property (nonatomic, assign, readwrite) int metalMemoryMb;
@property (nonatomic, copy, nullable) NSString *metalPoolPath;
@property (nonatomic, assign) uint64_t metalEpoch;
@property (nonatomic, assign) BOOL testMode;
@property (nonatomic, assign) BOOL linuxGuest;
@property (nonatomic, assign, readwrite) QemuVmState state;
@property (nonatomic, strong, readwrite) AsbIvshmemTransport *transport;
@property (nonatomic, copy, readwrite, nullable) NSString *gpuPayloadDirectory;
@property (nonatomic, strong, nullable) NSTask *gpuPayloadTask;
@property (nonatomic, strong) NSTask *task;          /* set only on the root NSTask path */
@property (nonatomic, strong) AsbNatPort *networkPort;
@property (nonatomic, strong, readwrite, nullable) AsbUsbPort *usb;
@property (nonatomic, assign) int monitorPort;       /* loopback HMP monitor (TCP) */
@end

@implementation QemuVm

- (instancetype)initWithName:(NSString *)name
                       vmDir:(NSURL *)vmDir
                       ramMb:(int)ramMb
                    cpuCores:(int)cpuCores
                  macAddress:(NSString *)macAddress
           storageController:(QemuStorageController)storageController
              metalMemoryMb:(int)metalMemoryMb
                  linuxGuest:(BOOL)linuxGuest
                    testMode:(BOOL)testMode {
    if ((self = [super init])) {
        _name = [name copy];
        _vmDir = vmDir;
        _ramMb = ramMb > 0 ? ramMb : 4096;
        _cpuCores = cpuCores > 0 ? cpuCores : 4;
        _macAddress = [macAddress copy];
        _storageController = storageController;
        _metalMemoryMb = metalMemoryMb;
        _linuxGuest = linuxGuest;
        _testMode = testMode;
        _state = QemuVmStateStopped;
    }
    return self;
}

+ (int)maximumMetalMemoryMb {
    const uint64_t poolWithExternalHeapWindow = ASB_GPUPV_MMIO_SIZE - ASB_GPUPV_MMIO_RESERVE_BYTES;
    const uint64_t ram = NSProcessInfo.processInfo.physicalMemory & ~UINT64_C(65535);
    unsigned low = 0, high = (unsigned)(poolWithExternalHeapWindow >> 20);
    while (low < high) {
        unsigned mid = low + (high - low + 1) / 2;
        uint64_t bytes = metalPoolBytes((uint64_t)mid << 20, ram, NULL);
        if (bytes && bytes <= poolWithExternalHeapWindow) low = mid;
        else high = mid - 1;
    }
    return (int)low;
}

#pragma mark - Vendored QEMU + firmware resolution

/* Dev fallback root: walk up from the bundle to the repo's vendored dist (the staged,
 * self-contained qemu + gzipped firmware produced by stage.sh). Mirrors
 * windows_payload_directory. Returns nil in a shipped app, where everything is embedded
 * under Contents/Resources/qemu (the Embed QEMU build phase). */
- (nullable NSString *)devDistRoot {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *cur = [NSBundle mainBundle].bundlePath;
    for (int i = 0; i < 8 && cur.length > 1; i++) {
        NSString *cand = [cur stringByAppendingPathComponent:@"vendor/qemu-ivshmem/dist"];
        if ([fm fileExistsAtPath:[cand stringByAppendingPathComponent:@"bin/qemu-system-aarch64"]]) return cand;
        cur = [cur stringByDeletingLastPathComponent];
    }
    return nil;
}

/* Bundle first (Contents/Resources/qemu/<rel>), then the vendored dist. QEMU + EDK2 are the only
 * non-Xcode vendored deps; everything else is built by Xcode. */
- (nullable NSString *)resolveUnder:(NSString *)rel {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *bundled = [[[NSBundle mainBundle].resourcePath
                          stringByAppendingPathComponent:@"qemu"] stringByAppendingPathComponent:rel];
    if (bundled && [fm fileExistsAtPath:bundled]) return bundled;
    NSString *dist = [self devDistRoot];
    if (dist) {
        NSString *p = [dist stringByAppendingPathComponent:rel];
        if ([fm fileExistsAtPath:p]) return p;
    }
    return nil;
}

- (nullable NSString *)qemuBinary {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *bundled = [[[NSBundle mainBundle].resourcePath
                          stringByAppendingPathComponent:@"qemu"] stringByAppendingPathComponent:@"bin/qemu-system-aarch64"];
    return [fm isExecutableFileAtPath:bundled] ? bundled : nil;
}

/* Decompress a gzip file to dest via the base-system /usr/bin/gunzip — present on every macOS
 * install with zero developer tools. Used for the gzipped EDK2 firmware. */
- (BOOL)gunzip:(NSString *)gz to:(NSString *)dest error:(NSError **)err {
    [[NSFileManager defaultManager] createFileAtPath:dest contents:nil attributes:nil];
    NSFileHandle *fh = [NSFileHandle fileHandleForWritingAtPath:dest];
    if (!fh) { if (err) *err = [self err:@"cannot open firmware output"]; return NO; }
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/gunzip"];
    t.arguments = @[ @"-c", gz ];
    t.standardOutput = fh;
    NSError *runErr = nil;
    if (![t launchAndReturnError:&runErr]) { [fh closeFile]; if (err) *err = runErr; return NO; }
    [t waitUntilExit];
    [fh closeFile];
    if (t.terminationStatus != 0) { if (err) *err = [self err:@"gunzip failed"]; return NO; }
    return YES;
}

#pragma mark - Lifecycle

- (void)setStateOnMain:(QemuVmState)st {
    self.state = st;
    QemuVmStateChange cb = self.onStateChange;
    if (cb) dispatch_async(dispatch_get_main_queue(), ^{ cb(st); });
}

- (void)logFmt:(NSString *)fmt, ... {
    va_list ap; va_start(ap, fmt);
    NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    QemuVmLog cb = self.onLog;
    if (cb) dispatch_async(dispatch_get_main_queue(), ^{ cb(msg); });
}

/* Create + size the ivshmem backing and publish the directory into it before QEMU maps it. */
- (BOOL)prepareIvshmemBacking:(NSString *)path error:(NSError **)err {
    int fd = open(path.fileSystemRepresentation, O_RDWR | O_CREAT, 0666);
    if (fd < 0) { if (err) *err = [self posixError:@"open ivshmem.bin"]; return NO; }
    if (ftruncate(fd, (off_t)ASB_SHM_BAR_SIZE) != 0) {
        int e = errno; close(fd);
        if (err) *err = [self err:[NSString stringWithFormat:@"ftruncate ivshmem.bin: %s", strerror(e)]];
        return NO;
    }
    void *bar = mmap(NULL, (size_t)ASB_SHM_BAR_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bar == MAP_FAILED) { close(fd); if (err) *err = [self posixError:@"mmap ivshmem.bin"]; return NO; }
    asb_shm_publish((uint8_t *)bar, ASB_SHM_BAR_SIZE);
    msync(bar, 4096, MS_SYNC);
    munmap(bar, (size_t)ASB_SHM_BAR_SIZE);
    close(fd);
    return YES;
}

static uint64_t gpuPoolEpoch(NSString *path) {
    return asb_gpu_pool_epoch(path.fileSystemRepresentation);
}

- (BOOL)prepareGpuBacking:(NSString *)path owner:(uid_t)owner group:(gid_t)group error:(NSError **)err {
    int dir = open(self.vmDir.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (dir < 0) { if (err) *err = [self posixError:@"open GPU directory"]; return NO; }
    struct stat info;
    NSError *error = nil;
    if (fstat(dir, &info) != 0)
        error = [self posixError:@"inspect GPU directory"];
    else if (info.st_uid != 0 && info.st_uid != owner)
        error = [self err:@"Invalid GPU directory owner"];
    else if (info.st_uid != owner && fchown(dir, owner, group) != 0)
        error = [self posixError:@"set GPU directory owner"];
    int fd = -1;
    if (!error) {
        fd = openat(dir, path.lastPathComponent.fileSystemRepresentation, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        if (fd < 0) error = [self posixError:@"open GPU backing"];
    }
    close(dir);
    if (error) { if (err) *err = error; return NO; }
    if (fstat(fd, &info) != 0)
        error = [self posixError:@"inspect GPU backing"];
    else if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || (info.st_uid != 0 && info.st_uid != owner))
        error = [self err:@"Invalid GPU backing file"];
    else if ((info.st_mode & 07777) != 0600 && fchmod(fd, 0600) != 0)
        error = [self posixError:@"set GPU backing permissions"];
    else if ((info.st_uid != owner || info.st_gid != group) && fchown(fd, owner, group) != 0)
        error = [self posixError:@"set GPU backing owner"];
    close(fd);
    if (err) *err = error;
    return error == nil;
}

static BOOL supportsArguments(NSString *binary, NSArray<NSString *> *arguments, NSString *expected) {
    NSTask *probe = [[NSTask alloc] init];
    probe.executableURL = [NSURL fileURLWithPath:binary];
    probe.arguments = arguments;
    probe.environment = @{ @"PATH": @"/usr/bin:/bin:/usr/sbin:/sbin", @"LANG": @"en_US.UTF-8" };
    probe.standardInput = NSFileHandle.fileHandleWithNullDevice;
    NSPipe *output = expected ? [NSPipe pipe] : nil;
    probe.standardOutput = output ? (id)output : NSFileHandle.fileHandleWithNullDevice;
    probe.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![probe launchAndReturnError:NULL]) return NO;
    NSData *data = [output.fileHandleForReading readDataToEndOfFile];
    [probe waitUntilExit];
    return probe.terminationReason == NSTaskTerminationReasonExit && probe.terminationStatus == 0 &&
        (!expected || [[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] containsString:expected]);
}

- (nullable NSString *)matchedGpuLauncherForQemu:(NSString *)qemu {
    NSBundle *bundle = NSBundle.mainBundle;
    NSString *bundledQemu = [bundle.resourcePath stringByAppendingPathComponent:@"qemu/bin/qemu-system-aarch64"];
    NSString *launcher = [bundle.bundlePath stringByAppendingPathComponent:@"Contents/Helpers/asb-gpu-launch"];
    if (![qemu isEqualToString:bundledQemu] ||
        ![[NSFileManager defaultManager] isExecutableFileAtPath:launcher])
        return nil;
    return supportsArguments(launcher, @[@"--probe"], nil) ? launcher : nil;
}

- (void)startWithCompletion:(void (^)(NSError *_Nullable))completion {
    void (^done)(NSError *) = ^(NSError *e) {
        if (completion) dispatch_async(dispatch_get_main_queue(), ^{ completion(e); });
    };

    NSString *qemu = [self qemuBinary];
    BOOL gpuPv = self.metalMemoryMb > 0;
    if (!qemu) { done([self err:@"Bundled qemu-system-aarch64 not found or not executable"]); return; }
    NSString *launcher = gpuPv ? [self matchedGpuLauncherForQemu:qemu] : nil;
    if (gpuPv && !launcher && self.linuxGuest) {
        done([self err:@"App Sandbox Metal GPU is unavailable for Ubuntu"]);
        return;
    }
    if (gpuPv && !launcher) {
        [self logFmt:@"[%@] App Sandbox Metal GPU is unavailable; starting with Software (WARP).", self.name];
    }
    if (!launcher) {
        [self launchQemu:qemu metalLauncher:nil completion:done];
        return;
    }
    if (self.linuxGuest) {
        [self launchQemu:qemu metalLauncher:launcher completion:done];
        return;
    }
    char temporary[] = "/private/tmp/asb-windows-gpu.XXXXXXXX";
    if (!mkdtemp(temporary)) {
        [self logFmt:@"[%@] %@; starting with Software (WARP).", self.name,
            [self posixError:@"create GPU staging directory"].localizedDescription];
        [self launchQemu:qemu metalLauncher:nil completion:done];
        return;
    }
    NSString *directory = [NSFileManager.defaultManager stringWithFileSystemRepresentation:temporary length:strlen(temporary)];
    [self setStateOnMain:QemuVmStateStarting];
    void (^payloadReady)(NSError *) = ^(NSError *error) {
            self.gpuPayloadTask = nil;
            if (self.state != QemuVmStateStarting) {
                [NSFileManager.defaultManager removeItemAtPath:directory error:nil];
                done([self err:@"VM start cancelled"]);
                return;
            }
            NSString *launchWithGpu = launcher;
            if (!error && chmod(directory.fileSystemRepresentation, 0711) != 0)
                error = [self posixError:@"prepare GPU payload for QEMU"];
            if (error) {
                [NSFileManager.defaultManager removeItemAtPath:directory error:nil];
                [self logFmt:@"[%@] App Sandbox Metal GPU: %@; starting with Software (WARP).",
                    self.name, error.localizedDescription];
                launchWithGpu = nil;
            } else {
                self.gpuPayloadDirectory = directory;
            }
            [self launchQemu:qemu metalLauncher:launchWithGpu completion:done];
    };
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *zip = [IsoPatchMac ensureSignedWinPayloadZipCached];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.state != QemuVmStateStarting || !zip.length) {
                payloadReady([self err:@"Windows ARM64 release archive unavailable"]);
                return;
            }
            self.gpuPayloadTask = [IsoPatchMac stageWindowsGpuPayloadAtURL:[NSURL fileURLWithPath:directory isDirectory:YES]
                releaseZip:zip completion:payloadReady];
        });
    });
}

- (void)launchQemu:(NSString *)qemu
     metalLauncher:(nullable NSString *)launcher
        completion:(void (^)(NSError *))completion {
    void (^done)(NSError *) = ^(NSError *error) {
        if (error && self.state == QemuVmStateStarting && !self.task)
            [self setStateOnMain:QemuVmStateStopped];
        completion(error);
    };
    BOOL gpuPv = launcher != nil;
    if (!gpuPv) self.metalMemoryMb = 0;
    uint32_t gpuPoolSlots = 0;
    uint64_t gpuPoolBytes = gpuPv ? metalPoolBytes((uint64_t)self.metalMemoryMb << 20,
        (uint64_t)self.ramMb << 20, &gpuPoolSlots) : 0;
    if (gpuPv && (!gpuPoolBytes || gpuPoolBytes > ASB_GPUPV_MMIO_SIZE - ASB_GPUPV_MMIO_RESERVE_BYTES)) {
        done([self err:@"App Sandbox Metal GPU backing does not fit the GPU aperture"]); return;
    }
    NSString *worker = [[[[NSBundle mainBundle].resourcePath stringByAppendingPathComponent:@"qemu"]
        stringByAppendingPathComponent:@"bin"] stringByAppendingPathComponent:@"vmnet-io"];
    if (![[NSFileManager defaultManager] isExecutableFileAtPath:worker]) {
        done([self err:@"Bundled vmnet-io worker not found or not executable"]); return;
    }
    if (self.storageController != QemuStorageNvme && self.storageController != QemuStorageVirtioScsi) {
        done([self err:@"Unsupported Windows storage controller"]); return;
    }
    /* Firmware ships gzipped (edk2-*.fd.gz, ~1.6 MB) and is decompressed with the base-system
     * /usr/bin/gunzip (zero developer-tool deps): the read-only code firmware once into a shared
     * cache, the writable vars template per-VM (below). */
    NSString *codeGz = [self resolveUnder:@"share/qemu/edk2-aarch64-code.fd.gz"];
    NSString *varsGz = [self resolveUnder:@"share/qemu/edk2-arm-vars.fd.gz"];
    if (!codeGz || !varsGz) { done([self err:@"vendored EDK2 firmware (.gz) not found"]); return; }

    NSFileManager *fmEdk = [NSFileManager defaultManager];
    NSString *fwDir = [[[[self.vmDir URLByDeletingLastPathComponent]   /* .../VMs */
                          URLByDeletingLastPathComponent]               /* .../<app support root> */
                         URLByAppendingPathComponent:@"firmware"] path];
    [fmEdk createDirectoryAtPath:fwDir withIntermediateDirectories:YES attributes:nil error:NULL];
    NSString *shareDir = fwDir;
    NSString *edk2Code = [fwDir stringByAppendingPathComponent:@"edk2-aarch64-code.fd"];
    if (![fmEdk fileExistsAtPath:edk2Code]) {
        NSError *gzErr = nil;
        if (![self gunzip:codeGz to:edk2Code error:&gzErr]) {
            done(gzErr ?: [self err:@"decompress EDK2 code firmware"]); return;
        }
    }

    NSString *gpuSurfacePath = [self.vmDir URLByAppendingPathComponent:@"gpupv-primary-surfaces.bin"].path;
    uint64_t priorGpuEpoch = gpuPv ? gpuPoolEpoch(gpuSurfacePath) : 0;
    NSString *diskPath = [VmDir diskImageURLFor:self.name].path;
    NSString *ivsPath  = [self.vmDir URLByAppendingPathComponent:@"ivshmem.bin"].path;
    NSString *varsPath = [self.vmDir URLByAppendingPathComponent:@"vars.fd"].path;

    if (![[NSFileManager defaultManager] fileExistsAtPath:diskPath]) {
        done([self err:@"disk.img not found (build it first)"]); return;
    }

    /* Per-VM writable NVRAM vars. Seed once from the EDK2 template, then PERSIST across boots (boot
     * entries the firmware writes must survive). testMode: Secure Boot stays off — our VDD/ivshmem/
     * VAD drivers are test-signed; no vTPM on ARM Windows. */
    if (![[NSFileManager defaultManager] fileExistsAtPath:varsPath]) {
        NSError *gzErr = nil;
        if (![self gunzip:varsGz to:varsPath error:&gzErr]) {
            done(gzErr ?: [self err:@"decompress EDK2 vars template"]);
            return;
        }
    }

    NSError *ivErr = nil;
    if (![self prepareIvshmemBacking:ivsPath error:&ivErr]) { done(ivErr); return; }

    self.monitorPort = [self allocLoopbackPort];
    if (self.monitorPort <= 0) { done([self err:@"could not allocate a monitor port"]); return; }

    if (self.state != QemuVmStateStarting) [self setStateOnMain:QemuVmStateStarting];

    if (geteuid() != 0) {
        [self setStateOnMain:QemuVmStateStopped];
        done([self err:@"The AppSandbox core must start with administrator privileges."]);
        return;
    }
    uid_t owner = [VmDir ownerUID];
    gid_t group = [VmDir ownerGID];
    NSError *gpuError = nil;
    if (gpuPv && ![self prepareGpuBacking:gpuSurfacePath owner:owner group:group error:&gpuError]) {
        done(gpuError); return;
    }
    NSError *networkError = nil;
    AsbNatNetwork *network = [AsbNatNetwork sharedNetworkWithError:&networkError];
    AsbNatPort *port = network ? [[AsbNatPort alloc] initWithNetwork:network name:self.name
        workerURL:[NSURL fileURLWithPath:worker] ownerUID:owner ownerGID:group error:&networkError] : nil;
    if (!port) {
        [self setStateOnMain:QemuVmStateStopped];
        done(networkError);
        return;
    }
    self.networkPort = port;
    [port startWithCompletion:^(NSError *attachError) {
        if (self.networkPort != port) { [port stop]; return; }
        if (self.state != QemuVmStateStarting || attachError) {
            [port stop];
            self.networkPort = nil;
            [self setStateOnMain:QemuVmStateStopped];
            done(attachError ?: [self err:@"VM start cancelled"]);
            return;
        }
        BOOL usbSupported = supportsArguments(qemu, @[@"-device", @"usb-ip,help"], @"usb-ip options:");
        NSMutableArray<NSString *> *launchArgs = [@[
            @"-name", self.name,
            @"-accel", @"hvf", @"-cpu", @"host",
            @"-M", @"virt,gic-version=3,highmem=on,memory-backend=networkram",
            @"-smp", [NSString stringWithFormat:@"%d", self.cpuCores],
            @"-m", [NSString stringWithFormat:@"%d", self.ramMb],
            @"-L", shareDir,
            @"-drive", [NSString stringWithFormat:@"if=pflash,format=raw,readonly=on,file=%@", edk2Code],
            @"-drive", [NSString stringWithFormat:@"if=pflash,format=raw,file=%@", varsPath],
            @"-object", [NSString stringWithFormat:@"memory-backend-file,id=ivshm,size=%llu,mem-path=%@,share=on",
                         ASB_SHM_BAR_SIZE, ivsPath],
            @"-device", @"ivshmem-plain,memdev=ivshm",
            /* No ramfb: with -display none nothing renders QEMU's framebuffer anyway, and a second guest
             * display adapter competes with the VDD for the desktop/primary path (we have no
             * SetDisplayConfig topology code). Dropping it leaves the VDD as the sole adapter, mirroring
             * the Hyper-V case where the desktop lands on the VDD with no topology setup. */
            @"-device", usbSupported ? @"qemu-xhci,id=usb,p2=15,p3=15" : @"qemu-xhci,id=usb",
            @"-device", @"usb-kbd", @"-device", @"usb-tablet",
            @"-device", self.linuxGuest ? @"virtio-blk-pci,drive=hdd,bootindex=0"
                : self.storageController == QemuStorageVirtioScsi
                ? @"virtio-scsi-pci,id=scsi0,iothread=diskio"
                : @"nvme,drive=hdd,serial=asb-nvme,bootindex=0",
            @"-drive", [NSString stringWithFormat:@"if=none,id=hdd,format=raw,file=%@",
                        [diskPath stringByReplacingOccurrencesOfString:@"," withString:@",,"]],
            @"-netdev", @"vhost-user,id=net0,chardev=netctrl,queues=1,vhostforce=on",
            @"-device", [NSString stringWithFormat:@"virtio-net-pci,netdev=net0,romfile=,mac=%@,ioeventfd=off,ctrl_guest_offloads=off", self.macAddress],
            @"-chardev", @"socket,id=netctrl,fd=0,server=off",
            @"-object", [NSString stringWithFormat:@"memory-backend-shm,id=networkram,size=%dM,share=on", self.ramMb],
            @"-display", @"none",
            @"-rtc", self.linuxGuest ? @"base=utc" : @"base=localtime",
            @"-monitor", [NSString stringWithFormat:@"tcp:127.0.0.1:%d,server,nowait", self.monitorPort],
        ] mutableCopy];
        if (gpuPv || self.deferNetworkUntilAgent) [launchArgs addObject:@"-S"];
        if (gpuPv) {
            HostGpuIdentity identity;
            BOOL vpci = !self.linuxGuest && [HostInfo metalGpuIdentity:&identity];
            NSString *gpuMachine = @"x-asb-vmbus-probe=on,x-asb-hyperv-probe=on,x-asb-hyperv-arm64-init-probe=on,x-asb-hyperv-synic-probe=on,x-asb-hyperv-native-hal-probe=on,x-asb-gpupv-channels=on";
            if (vpci) {
                gpuMachine = [gpuMachine stringByAppendingString:@",x-asb-gpupv-vpci=on"];
            } else {
                [launchArgs addObjectsFromArray:@[@"-device", @"asb-vrd-probe,id=gpupv"]];
            }
            [launchArgs addObjectsFromArray:@[
                @"-machine", gpuMachine,
                @"-global", [NSString stringWithFormat:@"asb-gpupv-global.x-surface-file=%@",
                    [gpuSurfacePath stringByReplacingOccurrencesOfString:@"," withString:@",,"]],
                @"-global", [NSString stringWithFormat:@"asb-gpupv-global.x-surface-pool-size=%llu",
                    (unsigned long long)gpuPoolBytes],
                @"-global", [NSString stringWithFormat:@"asb-gpupv-global.x-surface-pool-slots=%u", gpuPoolSlots],
                @"-global", [NSString stringWithFormat:@"asb-gpupv-global.x-dedicated-memory-size=%llu",
                    (unsigned long long)self.metalMemoryMb << 20],
                @"-global", @"asb-gpupv-adapter.x-driver-package=on"]];
            if (self.linuxGuest) {
                [launchArgs addObjectsFromArray:@[@"-global", @"asb-gpupv.x-linux-guest=on"]];
            } else {
                [launchArgs addObjectsFromArray:@[@"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-umd-file=%@",
                    [self.gpuPayloadDirectory stringByAppendingPathComponent:@"gpu/asb_umd12.dll"]]]];
            }
            if (vpci) {
                [launchArgs addObjectsFromArray:@[
                    @"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-physical-vendor-id=%u", identity.vendorId],
                    @"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-physical-device-id=%u", identity.deviceId],
                    @"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-physical-subvendor-id=%u", identity.subVendorId],
                    @"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-physical-subsystem-id=%u", identity.subSystemId],
                    @"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-physical-revision-id=%u", identity.revisionId],
                    @"-global", [NSString stringWithFormat:@"asb-gpupv-adapter.x-physical-bus-type=%u", identity.busType]
                ]];
            }
        }

        if (self.linuxGuest) {
            [launchArgs addObjectsFromArray:@[@"-device", @"virtio-serial-pci,id=serial0",
                @"-chardev", [NSString stringWithFormat:@"file,id=vc,path=%@",
                    [[self.vmDir URLByAppendingPathComponent:@"ubuntu-console.log"].path stringByReplacingOccurrencesOfString:@"," withString:@",,"]],
                @"-device", @"virtconsole,chardev=vc"]];
        }
        if (!self.linuxGuest && self.storageController == QemuStorageVirtioScsi) {
            [launchArgs addObjectsFromArray:@[
                @"-object", @"iothread,id=diskio",
                @"-device", @"scsi-hd,bus=scsi0.0,drive=hdd,serial=asb-scsi,bootindex=0",
            ]];
        }
        NSString *resources = [self.vmDir URLByAppendingPathComponent:@"resources.iso"].path;
        if ([[NSFileManager defaultManager] fileExistsAtPath:resources]) {
            [launchArgs addObjectsFromArray:@[@"-device", @"usb-storage,drive=setup",
                @"-drive", [NSString stringWithFormat:@"if=none,id=setup,media=cdrom,readonly=on,format=raw,file=%@",
                           [resources stringByReplacingOccurrencesOfString:@"," withString:@",,"]]]];
        }
        AsbUsbPort *usb = usbSupported ? [[AsbUsbPort alloc] initWithArguments:launchArgs] : nil;
        self.usb = usb;
        NSString *runWith = [NSString stringWithFormat:@"user=%u:%u,exit-with-parent=on",
            (unsigned)owner, (unsigned)group];
        [launchArgs addObjectsFromArray:@[@"-run-with", runWith]];
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:launcher ?: qemu];
        if (launcher) {
            NSArray<NSString *> *prefix = @[@"--run",
                [NSString stringWithFormat:@"%u", (unsigned)owner],
                [NSString stringWithFormat:@"%u", (unsigned)group],
                [NSString stringWithFormat:@"%llu", (unsigned long long)priorGpuEpoch],
                gpuSurfacePath, @"--"];
            task.arguments = [prefix arrayByAddingObjectsFromArray:launchArgs];
        } else {
            task.arguments = launchArgs;
        }
        task.environment = @{ @"PATH": @"/usr/bin:/bin:/usr/sbin:/sbin", @"LANG": @"en_US.UTF-8" };
        __block BOOL startupComplete = NO;
        __weak QemuVm *weakSelf = self;
        task.terminationHandler = ^(NSTask *t) {
            [usb stop];
            [port stop];
            QemuVm *s = weakSelf;
            if (!s) return;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (s.task != t) return;
                [s.transport close];
                s.transport = nil;
                s.networkPort = nil;
                s.usb = nil;
                s.task = nil;
                s->_exitedCleanly = t.terminationStatus == 0;
                [s logFmt:@"[%@] QEMU exited (status %d)", s.name, t.terminationStatus];
                if (launcher && s.state == QemuVmStateStarting && !s.linuxGuest) {
                    [s discardGpuPayload];
                    [s logFmt:@"[%@] App Sandbox Metal GPU did not initialize; starting with Software (WARP).", s.name];
                    [s launchQemu:qemu metalLauncher:nil completion:completion];
                    return;
                }
                [s setStateOnMain:QemuVmStateStopped];
                if (!startupComplete) completion([s err:s.linuxGuest ? @"App Sandbox Metal GPU did not initialize" : @"VM start cancelled"]);
            });
        };
        __weak AsbNatPort *weakPort = port;
        port.onFailure = ^(NSError *error) {
            QemuVm *s = weakSelf;
            if (!s || s.networkPort != weakPort || !s.task.isRunning) return;
            [s logFmt:@"[%@] Shared NAT failed: %@", s.name, error.localizedDescription];
            [s stop];
        };
        NSError *launchErr = nil;
        self.task = task;
        if (![port launchTask:task error:&launchErr]) {
            self.task = nil;
            [usb stop];
            self.usb = nil;
            [port stop];
            self.networkPort = nil;
            if (launcher && !self.linuxGuest) {
                [self discardGpuPayload];
                [self logFmt:@"[%@] Could not launch GPU worker: %@; starting with Software (WARP).",
                    self.name, launchErr.localizedDescription ?: @"unknown error"];
                [self launchQemu:qemu metalLauncher:nil completion:completion];
                return;
            }
            [self setStateOnMain:QemuVmStateStopped];
            done(launchErr ?: [self err:@"qemu launch failed"]);
            return;
        }
        [self logFmt:@"[%@] %@ launched by core (pid %d, guest execution uid %u)",
                      self.name, launcher ? @"GPU-PV coordinator" : @"QEMU", task.processIdentifier, (unsigned)owner];

        /* Map the published backing as the transport the channel helpers use. */
        self.transport = [[AsbIvshmemTransport alloc] initWithBackingPath:ivsPath];
        if (!self.transport) { [self logFmt:@"[%@] WARN: transport map failed", self.name]; }

        if (launcher || self.deferNetworkUntilAgent) {
            [self awaitStartup:task pool:gpuSurfacePath previousEpoch:priorGpuEpoch bytes:gpuPoolBytes
                         deadline:NSProcessInfo.processInfo.systemUptime + 40.0 ready:^{
                startupComplete = YES;
                [self setStateOnMain:QemuVmStateRunning];
                done(nil);
            }];
        } else {
            startupComplete = YES;
            [self setStateOnMain:QemuVmStateRunning];
            done(nil);
        }
    }];
}

- (BOOL)metalWorkerReady {
    if (!self.task.isRunning || !self.metalEpoch || !self.metalPoolPath || self.metalMemoryMb <= 0)
        return NO;
    uint64_t bytes = metalPoolBytes((uint64_t)self.metalMemoryMb << 20,
        (uint64_t)self.ramMb << 20, NULL);
    return asb_gpu_primary_ready_epoch(self.metalPoolPath.fileSystemRepresentation, bytes, (uint64_t)self.metalMemoryMb << 20) == self.metalEpoch;
}

- (void)awaitStartup:(NSTask *)task pool:(NSString *)pool previousEpoch:(uint64_t)epoch bytes:(uint64_t)bytes
               deadline:(NSTimeInterval)deadline ready:(dispatch_block_t)ready {
    if (self.task != task || !task.isRunning || self.state != QemuVmStateStarting) return;
    uint64_t readyEpoch = bytes ? asb_gpu_primary_ready_epoch(pool.fileSystemRepresentation, bytes, (uint64_t)self.metalMemoryMb << 20) : 0;
    NSString *command = self.deferNetworkUntilAgent ? @"set_link net0 off\ncont" : @"cont";
    if ((!bytes || (readyEpoch && readyEpoch != epoch)) && [self sendMonitor:command]) {
        if (self.deferNetworkUntilAgent)
            [self logFmt:@"[%@] Network link down until the Windows agent connects.", self.name];
        if (bytes) {
            self.metalPoolPath = pool;
            self.metalEpoch = readyEpoch;
            [self logFmt:@"[%@] App Sandbox Metal GPU accepted by QEMU with %d MiB dedicated capacity.",
                self.name, self.metalMemoryMb];
        }
        ready();
        return;
    }
    if (NSProcessInfo.processInfo.systemUptime >= deadline) {
        [self logFmt:@"[%@] QEMU startup timed out.", self.name];
        @try { [task terminate]; } @catch (__unused NSException *e) {}
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        [self awaitStartup:task pool:pool previousEpoch:epoch bytes:bytes deadline:deadline ready:ready];
    });
}

/* Bind a loopback TCP socket to port 0, read the kernel-assigned port, release it, and hand that
 * port to QEMU's -monitor. (Tiny TOCTOU window on loopback; acceptable for a control socket.) */
- (int)allocLoopbackPort {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    int port = 0;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
        socklen_t l = sizeof a;
        if (getsockname(s, (struct sockaddr *)&a, &l) == 0) port = ntohs(a.sin_port);
    }
    close(s);
    return port;
}

#pragma mark - Stop

/* Send a one-shot HMP command over the QEMU monitor (loopback TCP, so it works regardless of
 * whether QEMU is running as us or as root via AEWP). */
- (BOOL)sendMonitor:(NSString *)cmd {
    if (self.monitorPort <= 0) return NO;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return NO;
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)self.monitorPort);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) { close(s); return NO; }
    NSString *line = [cmd stringByAppendingString:@"\n"];
    const char *c = line.UTF8String;
    BOOL ok = send(s, c, strlen(c), 0) == (ssize_t)strlen(c);
    close(s);
    return ok;
}

- (void)connectDeferredNetwork {
    if (!self.deferNetworkUntilAgent || self.state != QemuVmStateRunning || !self.task.isRunning) return;
    if ([self sendMonitor:@"set_link net0 on"]) {
        self.deferNetworkUntilAgent = NO;
        [self logFmt:@"[%@] Windows agent online, network link up.", self.name];
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self connectDeferredNetwork];
    });
}

- (void)requestStop {
    if (self.state != QemuVmStateRunning) return;
    [self setStateOnMain:QemuVmStateStopping];
    [self logFmt:@"[%@] ACPI power-down (monitor system_powerdown)", self.name];
    [self sendMonitor:@"system_powerdown"];   /* guest sees the power button; SystemExited via terminationHandler */
}

- (void)stop {
    if (self.state == QemuVmStateStarting && !self.task) {
        if (self.gpuPayloadTask.isRunning) [self.gpuPayloadTask terminate];
        [self.networkPort stop];
        self.networkPort = nil;
        [self setStateOnMain:QemuVmStateStopped];
        return;
    }
    if (self.state == QemuVmStateStarting) [self setStateOnMain:QemuVmStateStopping];
    [self logFmt:@"[%@] force stop (monitor quit)", self.name];
    if (![self sendMonitor:@"quit"]) {
        @try { [self.task terminate]; } @catch (__unused NSException *e) {}
    }
}

- (void)discardGpuPayload {
    if (_gpuPayloadDirectory)
        [NSFileManager.defaultManager removeItemAtPath:_gpuPayloadDirectory error:nil];
    _gpuPayloadDirectory = nil;
}

- (void)dealloc {
    [_networkPort stop];
    [self discardGpuPayload];
}

#pragma mark - Errors

- (NSError *)err:(NSString *)msg {
    return [NSError errorWithDomain:@"QemuVm" code:1 userInfo:@{NSLocalizedDescriptionKey: msg}];
}
- (NSError *)posixError:(NSString *)what {
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:errno
                          userInfo:@{NSLocalizedDescriptionKey:
                                     [NSString stringWithFormat:@"%@: %s", what, strerror(errno)]}];
}

@end
