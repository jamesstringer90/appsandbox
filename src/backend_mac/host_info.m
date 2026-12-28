#import "host_info.h"
#import "vm_dir.h"

#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include "../../tools/iso-patch/image_cache.h"
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static uint32_t gpuRegistryId(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    uint32_t result = 0;
    if (value) {
        if (CFGetTypeID(value) == CFDataGetTypeID() &&
            CFDataGetLength((CFDataRef)value) == sizeof(result)) {
            CFDataGetBytes((CFDataRef)value, CFRangeMake(0, sizeof(result)), (UInt8 *)&result);
            result = CFSwapInt32LittleToHost(result);
        }
        CFRelease(value);
    }
    return result;
}

static uint32_t gpuPlatformDeviceId(io_registry_entry_t entry) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, CFSTR("IONameMatched"), kCFAllocatorDefault, 0);
    uint32_t result = 0;
    if (value) {
        char name[64];
        if (CFGetTypeID(value) == CFStringGetTypeID() &&
            CFStringGetCString((CFStringRef)value, name, sizeof(name), kCFStringEncodingASCII) &&
            !strncmp(name, "gpu,t", 5) && name[5] &&
            name[5 + strspn(name + 5, "0123456789abcdefABCDEF")] == '\0') {
            char *end = NULL;
            unsigned long identifier = strtoul(name + 5, &end, 16);
            if (!*end && identifier <= UINT16_MAX) result = (uint32_t)identifier;
        }
        CFRelease(value);
    }
    return result;
}

@implementation HostInfo

+ (int)hostCores {
    int ncpu = 0;
    size_t sz = sizeof(ncpu);
    if (sysctlbyname("hw.logicalcpu", &ncpu, &sz, NULL, 0) != 0 || ncpu <= 0) {
        ncpu = (int)[[NSProcessInfo processInfo] activeProcessorCount];
    }
    return ncpu;
}

+ (int)hostRamMb {
    uint64_t bytes = [[NSProcessInfo processInfo] physicalMemory];
    return (int)(bytes / (1024ULL * 1024ULL));
}

+ (int)freeGb {
    return MAX(0, [self freeGbForDirectory:@""]);
}

+ (NSDictionary *)cachedImages {
    NSURL *cache = [VmDir vmsRootDirectory].URLByDeletingLastPathComponent;
    CachedImages images = {0};
    int64_t macOS = 0;
    for (NSURL *file in [NSFileManager.defaultManager contentsOfDirectoryAtURL:cache
            includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:nil]) {
        struct stat st;
        if (lstat(file.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        NSString *name = file.lastPathComponent;
        if ([name isEqualToString:ASB_RESTORE_IMAGE_NAME]) macOS = st.st_mtime;
        else image_cache_entry(&images, name.UTF8String, st.st_mtime);
    }
    return @{ @"windows11": @(images.windows), @"ubuntu2604lts": @(images.ubuntu), @"omarchy": @(images.omarchy),
              @"macos27": @(macOS), @"directory": cache.path };
}

+ (int)freeGbForDirectory:(NSString *)directory {
    NSString *path = directory.length ? directory : [VmDir vmsRootDirectory].path;
    if (![path hasPrefix:@"/"] ||
        [path rangeOfCharacterFromSet:[NSCharacterSet controlCharacterSet]].location != NSNotFound)
        return -1;

    NSFileManager *fm = [NSFileManager defaultManager];
    BOOL isDirectory = NO;
    if (![fm fileExistsAtPath:path isDirectory:&isDirectory] || !isDirectory)
        return -1;

    NSError *err = nil;
    NSDictionary *attrs = [fm attributesOfFileSystemForPath:path error:&err];
    if (!attrs || err) return -1;

    NSNumber *freeBytes = attrs[NSFileSystemFreeSize];
    if (!freeBytes) return -1;
    unsigned long long freeGb = [freeBytes unsignedLongLongValue] / (1024ULL * 1024ULL * 1024ULL);
    return freeGb > INT_MAX ? INT_MAX : (int)freeGb;
}

+ (NSString *)hostGpuName {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    NSString *name = [device.name copy];
    return name ?: @"";
}

+ (BOOL)metalGpuIdentity:(HostGpuIdentity *)identity {
    if (!identity) return NO;
    *identity = (HostGpuIdentity){0};
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return NO;
    CFMutableDictionaryRef matching = IORegistryEntryIDMatching(device.registryID);
    if (!matching) return NO;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (!service) return NO;
    identity->vendorId = gpuRegistryId(service, CFSTR("vendor-id"));
    identity->deviceId = gpuRegistryId(service, CFSTR("device-id"));
    if (!identity->deviceId) identity->deviceId = gpuPlatformDeviceId(service);
    identity->subVendorId = gpuRegistryId(service, CFSTR("subsystem-vendor-id"));
    identity->subSystemId = gpuRegistryId(service, CFSTR("subsystem-id"));
    identity->revisionId = gpuRegistryId(service, CFSTR("revision-id"));
    IOObjectRelease(service);
    return identity->vendorId && identity->vendorId < UINT16_MAX &&
           identity->deviceId && identity->deviceId < UINT16_MAX &&
           identity->subVendorId <= UINT16_MAX &&
           identity->subSystemId <= UINT16_MAX && identity->revisionId <= UINT8_MAX;
}

+ (int)metalWorkingSetMb {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    return (int)MIN(device.recommendedMaxWorkingSetSize >> 20, (NSUInteger)INT_MAX);
}

@end
