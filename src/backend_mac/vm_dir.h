/*
 * vm_dir -- On-disk layout of a macOS VM.
 *
 * Each VM lives at ~/Library/Application Support/AppSandbox/VMs/<name>/
 * and contains:
 *   disk.img        -- raw disk image (VZDiskImageStorageDeviceAttachment)
 *   aux.img         -- VZMacAuxiliaryStorage (NVRAM + firmware data)
 *   hardware.bin    -- VZMacHardwareModel dataRepresentation
 *   machine-id.bin  -- VZMacMachineIdentifier dataRepresentation
 */

#import <Foundation/Foundation.h>
#include <sys/types.h>

NS_ASSUME_NONNULL_BEGIN

#define ASB_RESTORE_IMAGE_NAME @"restore-macos27.ipsw"

@interface VmDir : NSObject

+ (uid_t)ownerUID;
+ (gid_t)ownerGID;
+ (NSURL *)vmsRootDirectory;
+ (NSURL *)directoryForVm:(NSString *)name;
+ (NSDictionary *)displaySettingsForVm:(NSString *)name;
+ (BOOL)saveDisplaySettings:(NSDictionary *)settings forVm:(NSString *)name error:(NSError **)error;
+ (NSURL *)diskDirectoryForVm:(NSString *)name;
/* Empty selects the default VM directory. Custom parents must already exist. */
+ (NSString *)normalizedDiskDirectory:(NSString *)directory;
+ (nullable NSString *)validationErrorForDiskDirectory:(NSString *)directory
                                                vmName:(NSString *)name;

+ (NSURL *)diskImageURLFor:(NSString *)name;
+ (NSURL *)auxiliaryStorageURLFor:(NSString *)name;
+ (NSURL *)hardwareModelURLFor:(NSString *)name;
+ (NSURL *)machineIdentifierURLFor:(NSString *)name;

+ (BOOL)ensureDirectoryFor:(NSString *)name error:(NSError **)error;
+ (BOOL)vmExists:(NSString *)name;
+ (BOOL)deleteVm:(NSString *)name error:(NSError **)error;

@end

NS_ASSUME_NONNULL_END
