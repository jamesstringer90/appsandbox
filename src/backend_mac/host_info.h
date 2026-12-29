/*
 * host_info -- Host machine resource snapshot for the macOS backend.
 *
 * Mirrors the fields produced by the Windows ui.c build_host_info_json
 * so the shared web UI can render the same "Host" panel on both
 * platforms.
 */

#import <Foundation/Foundation.h>

typedef struct {
    uint32_t vendorId, deviceId, subVendorId, subSystemId, revisionId, busType;
} HostGpuIdentity;

@interface HostInfo : NSObject

+ (int)hostCores;

/* Physical RAM in megabytes. */
+ (int)hostRamMb;

/* Free bytes on the volume that backs the VMs root directory, as GB. */
+ (int)freeGb;
+ (NSDictionary *)cachedImages;

/* Empty selects the default VM root; invalid or unavailable paths return -1. */
+ (int)freeGbForDirectory:(NSString *)directory;

/* Host GPU name (e.g. "Apple M3 Pro"). VM guests implicitly share this GPU. */
+ (NSString *)hostGpuName;

+ (BOOL)metalGpuIdentity:(HostGpuIdentity *)identity;

+ (int)metalWorkingSetMb;

@end
