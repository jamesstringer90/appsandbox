#define __STDC_WANT_LIB_EXT1__ 1
#import "iso_patch_mac.h"
#include "linux_deps.h"
#include "linux_provision.h"
#import "vm_dir.h"               /* AppSandbox support root (sibling of VMs/) for the driver cache */
#import "asb_network_mac.h"
#import <Carbon/Carbon.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#import "../../tools/provision/win_provision.h"  /* shared answer-file generator (same source the Windows backend uses) */


static NSString *windows_input_locale_for_source(NSString *sourceID) {
    if (!sourceID.length) return nil;
    NSDictionary<NSString *, NSString *> *layouts = @{
        @"com.apple.keylayout.ABC": @"0409:00000409",
        @"com.apple.keylayout.US": @"0409:00000409",
        @"com.apple.keylayout.USInternational-PC": @"0409:00020409",
        @"com.apple.keylayout.Dvorak": @"0409:00010409",
        @"com.apple.keylayout.Dvorak-Left": @"0409:00030409",
        @"com.apple.keylayout.Dvorak-Right": @"0409:00040409",
        @"com.apple.keylayout.British": @"0809:00000809",
        @"com.apple.keylayout.British-PC": @"0809:00000809",
        @"com.apple.keylayout.German": @"0407:00000407",
        @"com.apple.keylayout.German-DIN-2137": @"0407:00000407",
        @"com.apple.keylayout.Austrian": @"0c07:00000407",
        @"com.apple.keylayout.SwissGerman": @"0807:00000807",
        @"com.apple.keylayout.French": @"040c:0000040c",
        @"com.apple.keylayout.French-PC": @"040c:0000040c",
        @"com.apple.keylayout.CanadianFrench-PC": @"0c0c:00001009",
        @"com.apple.keylayout.SwissFrench": @"100c:0000100c",
        @"com.apple.keylayout.Spanish-ISO": @"0c0a:0000040a",
        @"com.apple.keylayout.Italian-Pro": @"0410:00000410",
        @"com.apple.keylayout.Portuguese": @"0816:00000816",
        @"com.apple.keylayout.Brazilian-ABNT2": @"0416:00010416",
        @"com.apple.keylayout.Russian": @"0419:00000419",
        @"com.apple.keylayout.RussianWin": @"0419:00000419",
        @"com.apple.keylayout.PolishPro": @"0415:00000415",
        @"com.apple.inputmethod.SCIM.ITABC": @"zh-CN",
        @"com.apple.inputmethod.TCIM.Zhuyin": @"zh-TW",
        @"com.apple.inputmethod.TCIM.Cangjie": @"0404:{531FDEBF-9B4C-4A43-A2AA-960E8FCDC732}{4BDF9F03-C7D3-11D4-B2AB-0080C882687E}",
        @"com.apple.inputmethod.TCIM.Sucheng": @"0404:{531FDEBF-9B4C-4A43-A2AA-960E8FCDC732}{6024B45F-5C54-11D4-B921-0080C882687E}",
        @"com.apple.inputmethod.Korean.2SetKorean": @"ko-KR"
    };
    NSString *locale = sourceID ? layouts[sourceID] : nil;
    if (!locale && [sourceID hasPrefix:@"com.apple.inputmethod.Kotoeri."])
        locale = @"ja-JP";
    return locale;
}

static NSString *windows_input_locale(void) {
    TISInputSourceRef source = TISCopyCurrentKeyboardInputSource();
    if (!source) return nil;
    NSString *sourceID = (__bridge NSString *)TISGetInputSourceProperty(source, kTISPropertyInputSourceID);
    NSString *locale = windows_input_locale_for_source(sourceID);
    if (sourceID && !locale)
        NSLog(@"Windows keyboard: no input profile mapping for %@", sourceID);
    CFRelease(source);
    return locale;
}

static void read_linux_region(AsbLinuxProvisioning *settings, char *locale, size_t capacity) {
    NSString *identifier = NSLocale.currentLocale.localeIdentifier;
    const char *owner = getenv("SUDO_USER");
    if (getuid() == 0 && owner && *owner) {
        NSString *home = NSHomeDirectoryForUser(@(owner));
        NSURL *preferences = home ? [NSURL fileURLWithPath:
            [home stringByAppendingPathComponent:@"Library/Preferences/.GlobalPreferences.plist"]] : nil;
        id locale = preferences ? [NSDictionary dictionaryWithContentsOfURL:preferences error:nil][@"AppleLocale"] : nil;
        if ([locale isKindOfClass:NSString.class] && [locale length]) identifier = locale;
    }
    NSDictionary *parts = [NSLocale componentsFromLocaleIdentifier:identifier];
    NSMutableArray<NSString *> *tag = [NSMutableArray array];
    for (NSString *key in @[NSLocaleLanguageCode, NSLocaleScriptCode, NSLocaleCountryCode])
        if ([parts[key] length]) [tag addObject:parts[key]];
    asb_linux_locale_from_tag([tag componentsJoinedByString:@"-"].UTF8String, locale, capacity);
    settings->locale = locale;

    TISInputSourceRef source = TISCopyCurrentKeyboardInputSource();
    if (!source) return;
    NSString *sourceID = (__bridge NSString *)TISGetInputSourceProperty(source, kTISPropertyInputSourceID);
    NSString *profile = windows_input_locale_for_source(sourceID);
    const char *idField = strchr(profile.UTF8String ?: "", ':');
    uint32_t klid = 0;
    if (idField && strlen(++idField) == 8) {
        char *end = NULL;
        unsigned long value = strtoul(idField, &end, 16);
        if (*end == '\0') klid = (uint32_t)value;
    }
    const char *variant;
    const char *layout = asb_linux_xkb_layout(klid, &variant);
    const char *inputMethod = NULL;
    NSArray<NSString *> *macLayouts = @[@"com.apple.keylayout.ABC", @"com.apple.keylayout.British",
        @"com.apple.keylayout.French", @"com.apple.keylayout.German", @"com.apple.keylayout.Italian",
        @"com.apple.keylayout.Portuguese", @"com.apple.keylayout.Russian"];
    if (sourceID && [macLayouts containsObject:sourceID]) variant = "mac";
    CFTypeRef type = TISGetInputSourceProperty(source, kTISPropertyInputSourceType);
    if (type && !CFEqual(type, kTISTypeKeyboardLayout)) {
        NSArray<NSString *> *languages = (__bridge NSArray *)TISGetInputSourceProperty(source, kTISPropertyInputSourceLanguages);
        NSDictionary *language = [NSLocale componentsFromLocaleIdentifier:languages.firstObject ?: @""];
        NSString *code = language[NSLocaleLanguageCode];
        if ([code isEqualToString:@"ja"]) {
            layout = KBGetLayoutType(LMGetKbdType()) == kKeyboardJIS ? "jp" : "us";
            variant = "";
            inputMethod = "mozc-jp";
        } else if ([code isEqualToString:@"ko"]) {
            layout = "kr";
            variant = "kr104";
            inputMethod = "hangul";
        } else if ([code isEqualToString:@"zh"]) {
            NSString *region = language[NSLocaleCountryCode];
            BOOL traditional = [language[NSLocaleScriptCode] isEqualToString:@"Hant"] ||
                [@[@"TW", @"HK", @"MO"] containsObject:region ?: @""];
            layout = "us";
            variant = "";
            inputMethod = traditional ? "chewing" : "libpinyin";
        }
    }
    settings->keyboard = layout;
    settings->keyboard_variant = *variant ? variant : NULL;
    settings->input_method = inputMethod;
    CFRelease(source);
}

@implementation IsoPatchMac

+ (nullable NSString *)toolPath {
    NSFileManager *fm = [NSFileManager defaultManager];

    /* 1. Bundled next to the host app. */
    NSString *res = [[NSBundle mainBundle].resourcePath
                        stringByAppendingPathComponent:@"iso-patch-mac"];
    if (res && [fm fileExistsAtPath:res]) return res;

    /* 2. Dev fallback: walk up from the bundle to the source tree. */
    NSString *cur = [NSBundle mainBundle].bundlePath;
    for (int i = 0; i < 6 && cur.length > 1; i++) {
        NSString *candidate = [cur stringByAppendingPathComponent:
                                 @"tools/iso-patch-mac/build/iso-patch-mac"];
        if ([fm fileExistsAtPath:candidate]) return candidate;
        cur = [cur stringByDeletingLastPathComponent];
    }
    return nil;
}

#pragma mark - Stdout protocol parser

/* Parses a single line from the CLI's stdout; updates progress/final state. */
+ (void)parseLine:(NSString *)line
         progress:(IsoPatchProgress)progressBlock
        finalPath:(NSString **)finalPath
        finalErr:(NSString **)finalErr {
    if ([line hasPrefix:@"STATUS:"]) {
        NSString *s = [line substringFromIndex:7];
        if (progressBlock) {
            dispatch_async(dispatch_get_main_queue(), ^{ progressBlock(-1.0, s); });
        }
        return;
    }
    if ([line hasPrefix:@"PROGRESS:"]) {
        NSString *rest = [line substringFromIndex:9];
        NSRange colon = [rest rangeOfString:@":"];
        int pct = (int)[rest intValue];
        NSString *step = (colon.location != NSNotFound)
            ? [rest substringFromIndex:colon.location + 1] : @"";
        double frac = (double)pct / 100.0;
        if (progressBlock) {
            dispatch_async(dispatch_get_main_queue(), ^{ progressBlock(frac, step); });
        }
        return;
    }
    if ([line hasPrefix:@"LOG:"]) {
        NSLog(@"iso-patch-mac: %@", [line substringFromIndex:4]);
        return;
    }
    if ([line hasPrefix:@"LANG:"]) {
        /* Detected ISO language -> delivered raw via the LANG sentinel. buildWindowsDiskWithISO
         * re-generates unattend.xml in-process with this tag (mirrors the Windows backend's
         * asb_core.c LANG: re-gen) and re-emits the "Detected ISO language" log to the caller. */
        NSString *tag = [line substringFromIndex:5];
        if (progressBlock) {
            dispatch_async(dispatch_get_main_queue(), ^{ progressBlock(ISO_PATCH_PROGRESS_LANG, tag); });
        }
        return;
    }
    if ([line hasPrefix:@"DONE:"]) {
        if (finalPath) *finalPath = [line substringFromIndex:5];
        return;
    }
    if ([line hasPrefix:@"ERROR:"]) {
        if (finalErr) *finalErr = [line substringFromIndex:6];
        return;
    }
}

/* Consumes the pipe, calling parseLine: for each complete line. Fires
 * `completion` on the main queue when EOF is reached. */
+ (void)drainFileHandle:(NSFileHandle *)fh
                 pipeFP:(FILE *)pipeFP
                progress:(IsoPatchProgress)progressBlock
              completion:(IsoPatchCompletion)completion {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        __block NSString *finalPath = nil;
        __block NSString *finalErr  = nil;

        NSMutableData *buf = [NSMutableData data];
        while (true) {
            NSData *chunk = nil;
            if (fh) {
                chunk = [fh availableData];
                if (chunk.length == 0) break;
            } else if (pipeFP) {
                char cbuf[4096];
                size_t r = fread(cbuf, 1, sizeof(cbuf), pipeFP);
                if (r == 0) break;
                chunk = [NSData dataWithBytes:cbuf length:r];
            } else {
                break;
            }
            [buf appendData:chunk];

            const char *bytes = buf.bytes;
            NSUInteger len = buf.length;
            NSUInteger start = 0;
            for (NSUInteger i = 0; i < len; i++) {
                if (bytes[i] != '\n') continue;
                NSString *line = [[NSString alloc] initWithBytes:bytes + start
                                                           length:i - start
                                                         encoding:NSUTF8StringEncoding];
                if (line.length) {
                    [self parseLine:line
                           progress:progressBlock
                          finalPath:&finalPath
                          finalErr:&finalErr];
                }
                start = i + 1;
            }
            if (start > 0) {
                [buf replaceBytesInRange:NSMakeRange(0, start) withBytes:NULL length:0];
            }
        }
        if (pipeFP) fclose(pipeFP);

        NSError *err = nil;
        if (finalErr) {
            err = [NSError errorWithDomain:@"IsoPatchMac" code:2
                     userInfo:@{NSLocalizedDescriptionKey: finalErr}];
        } else if (!finalPath) {
            err = [NSError errorWithDomain:@"IsoPatchMac" code:3
                     userInfo:@{NSLocalizedDescriptionKey:
                                @"iso-patch-mac exited without DONE or ERROR"}];
        }
        dispatch_async(dispatch_get_main_queue(), ^{ completion(err); });
    });
}

#pragma mark - Core-owned workers

static NSMutableSet<NSTask *> *s_workers;
static BOOL s_workersStopping;

+ (void)stopWorkers {
    NSArray<NSTask *> *workers;
    @synchronized(self) {
        s_workersStopping = YES;
        workers = s_workers.allObjects;
    }
    for (NSTask *task in workers) if (task.isRunning) kill(task.processIdentifier, SIGTERM);
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:15.0];
    for (NSTask *task in workers) {
        while (task.isRunning && deadline.timeIntervalSinceNow > 0) usleep(20000);
        if (task.isRunning) {
            pid_t pid = task.processIdentifier;
            if (getpgid(pid) == pid) kill(-pid, SIGKILL);
            else kill(pid, SIGKILL);
        }
    }
}

/* Returns the launched task, or nil on failure (completion fired with error). */
+ (nullable NSTask *)runWorkerArgs:(NSArray<NSString *> *)args
                            networkPort:(nullable AsbNatPort *)port
                                progress:(IsoPatchProgress)progressBlock
                              completion:(IsoPatchCompletion)completion {
    NSString *tool = [self toolPath];
    if (!tool) {
        [port stop];
        completion([NSError errorWithDomain:@"IsoPatchMac" code:1
                     userInfo:@{NSLocalizedDescriptionKey:
                                @"iso-patch-mac binary not found"}]);
        return nil;
    }

    NSTask *task = [[NSTask alloc] init];
    task.launchPath = tool;
    task.arguments  = args;
    task.environment = @{@"PATH": @"/usr/bin:/bin:/usr/sbin:/sbin", @"LANG": @"en_US.UTF-8"};
    NSPipe *outPipe = [NSPipe pipe];
    task.standardOutput = outPipe;
    task.standardError  = outPipe; /* merge so errors show up in our parser */

    __weak NSTask *weakTask = task;
    port.onFailure = ^(NSError *error) {
        NSTask *worker = weakTask;
        if (worker.isRunning) [worker terminate];
    };
    task.terminationHandler = ^(NSTask *worker) {
        [port stop];
        @synchronized(self) { [s_workers removeObject:worker]; }
    };
    NSError *launchErr = nil;
    BOOL launched = NO;
    @synchronized(self) {
        if (!s_workersStopping) {
            launched = port ? [port launchTask:task error:&launchErr] : [task launchAndReturnError:&launchErr];
            if (launched) {
                if (!s_workers) s_workers = [NSMutableSet set];
                [s_workers addObject:task];
            }
        } else {
            launchErr = [NSError errorWithDomain:NSCocoaErrorDomain code:NSUserCancelledError userInfo:nil];
        }
    }
    if (!launched) {
        [port stop];
        completion(launchErr);
        return nil;
    }

    [self drainFileHandle:outPipe.fileHandleForReading
                   pipeFP:NULL
                 progress:progressBlock
               completion:^(NSError *error) {
                   dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                       [task waitUntilExit];
                       [port stop];
                       NSError *result = error;
                       if (!result && task.terminationStatus != 0)
                           result = [NSError errorWithDomain:@"IsoPatchMac" code:task.terminationStatus
                               userInfo:@{NSLocalizedDescriptionKey: @"iso-patch-mac worker failed"}];
                       dispatch_async(dispatch_get_main_queue(), ^{ completion(result); });
                   });
               }];
    return task;
}

+ (nullable NSTask *)runWorkerArgs:(NSArray<NSString *> *)args
                          progress:(IsoPatchProgress)progressBlock
                        completion:(IsoPatchCompletion)completion {
    return [self runWorkerArgs:args networkPort:nil progress:progressBlock completion:completion];
}

+ (void)growDiskAtURL:(NSURL *)diskURL diskGb:(int)diskGb guestType:(NSString *)guestType
           completion:(IsoPatchCompletion)completion {
    [self runWorkerArgs:@[@"grow-disk", diskURL.path, @(diskGb).stringValue, guestType.lowercaseString]
                progress:nil completion:completion];
}

#pragma mark - Privileged workers

+ (void)runPrivilegedArgs:(NSArray<NSString *> *)args
                  progress:(IsoPatchProgress)progressBlock
                completion:(IsoPatchCompletion)completion {
    NSString *tool = [self toolPath];
    if (!tool) {
        completion([NSError errorWithDomain:@"IsoPatchMac" code:1
                     userInfo:@{NSLocalizedDescriptionKey:
                                @"iso-patch-mac binary not found"}]);
        return;
    }

    if (geteuid() == 0) {
        [self runWorkerArgs:args progress:progressBlock completion:completion];
        return;
    }

    completion([NSError errorWithDomain:@"IsoPatchMac" code:1 userInfo:@{
        NSLocalizedDescriptionKey: @"The AppSandbox core must start with administrator privileges." }]);
}

#pragma mark - Public API

+ (void)fetchLatestIpswToURL:(NSURL *)ipswURL
                     progress:(IsoPatchProgress)progressBlock
                   completion:(IsoPatchCompletion)completion {
    [self runWorkerArgs:@[@"fetch-ipsw", @"--output", ipswURL.path]
               progress:progressBlock
             completion:completion];
}

+ (void)installMacOSWithName:(NSString *)name
                       vmDir:(NSURL *)vmDir
                    ipswURL:(NSURL *)ipswURL
                       ramMb:(int)ramMb
                       cpus:(int)cpus
                      diskGb:(int)diskGb
                  macAddress:(NSString *)macAddress
                   progress:(IsoPatchProgress)progressBlock
                 completion:(IsoPatchCompletion)completion {
    NSArray *args = @[
        @"install",
        @"--name",     name,
        @"--vm-dir",   vmDir.path,
        @"--disk-path", [VmDir diskImageURLFor:name].path,
        @"--ipsw",     ipswURL.path,
        @"--ram-mb",   [NSString stringWithFormat:@"%d", ramMb],
        @"--cpus",     [NSString stringWithFormat:@"%d", cpus],
        @"--disk-gb",  [NSString stringWithFormat:@"%d", diskGb],
        @"--mac-address", macAddress,
        @"--network-fd", @"0",
    ];
    NSError *networkError = nil;
    AsbNatNetwork *network = [AsbNatNetwork sharedNetworkWithError:&networkError];
    AsbNatPort *port = network ? [[AsbNatPort alloc] initWithNetwork:network
        name:name error:&networkError] : nil;
    if (!port) { completion(networkError); return; }
    [port startWithCompletion:^(NSError *error) {
        if (error) { [port stop]; completion(error); return; }
        [self runWorkerArgs:args networkPort:port progress:progressBlock completion:completion];
    }];
}

#pragma mark - build-windows

/* Generate unattend.xml in-process -- the password is encoded HERE (in the daemon) and only the
 * obfuscated answer file is ever handed to the build-windows child, which never sees the plaintext.
 * This is the exact mirror of generate_unattend_vhdx -> asb_provision_unattend in the Windows
 * backend (src/backend_win/disk_util.c / asb_core.c vhdx_create_thread). */
static BOOL write_unattend_xml(NSString *path, NSString *vmName, NSString *user,
                               NSString *pass, NSString *lang, NSString *inputLocale, BOOL testMode, int templateMode) {
    FILE *fu = fopen(path.fileSystemRepresentation, "wb");
    if (!fu) return NO;
    int rc = templateMode == 1 ? asb_provision_unattend_template(fu, vmName.UTF8String, "arm64", testMode, 1)
        : (templateMode == 2 ? asb_provision_unattend_instance : asb_provision_unattend)(fu, vmName.UTF8String, user.UTF8String,
                                    pass.length ? pass.UTF8String : "",
                                    "arm64", testMode ? 1 : 0, /*is_arm64=*/1,
                                    lang.length ? lang.UTF8String : "en-US",
                                    inputLocale.UTF8String);
    fclose(fu);
    return rc == 0;
}

/* Generate setup.cmd + SetupComplete.cmd in-process (no secrets; same shared source as Windows). */
static BOOL write_prov_scripts(NSString *dir, NSString *sshMsiName, BOOL fromMedia) {
    BOOL ok = YES;
    FILE *fs = fopen([dir stringByAppendingPathComponent:@"setup.cmd"].fileSystemRepresentation, "wb");
    if (fs) { if (asb_provision_setup_cmd(fs, 1, fromMedia) != 0) ok = NO; fclose(fs); } else ok = NO;
    FILE *fc = fopen([dir stringByAppendingPathComponent:@"SetupComplete.cmd"].fileSystemRepresentation, "wb");
    if (fc) { if (asb_provision_setupcomplete(fc, sshMsiName.length ? sshMsiName.UTF8String : NULL, fromMedia) != 0) ok = NO; fclose(fc); } else ok = NO;
    return ok;
}

+ (void)buildWindowsDiskWithISO:(NSURL *)isoURL
                        outDisk:(NSURL *)outDiskURL
               signedPayloadZip:(NSString *)signedPayloadZip
                      netkvmZip:(nullable NSString *)netkvmZip
                     vioscsiZip:(nullable NSString *)vioscsiZip
                     sshMsiPath:(nullable NSString *)sshMsiPath
                         vmName:(NSString *)vmName
                      adminUser:(NSString *)adminUser
                      adminPass:(NSString *)adminPass
                           lang:(nullable NSString *)lang
                         diskGb:(int)diskGb
                       testMode:(BOOL)testMode
                   templateMode:(int)templateMode
                       progress:(nullable IsoPatchProgress)progressBlock
                     completion:(IsoPatchCompletion)completion {
    NSFileManager *fm = [NSFileManager defaultManager];

    /* Generate the provisioning files IN-PROCESS (mirrors the Windows daemon's vhdx_create_thread:
     * it generates unattend.xml/setup.cmd/SetupComplete.cmd itself and hands iso-patch.exe only a
     * --stage manifest). The password is encoded here via the shared asb_provision_unattend and the
     * child receives only --prov-dir -- the plaintext never crosses the process boundary. The initial
     * unattend uses en-US; build-windows reports the install.wim language via the LANG sentinel and we
     * re-generate it below, exactly like asb_core.c re-runs generate_unattend_vhdx on "LANG:". */
    NSString *provDir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                            [NSString stringWithFormat:@"asb-winprov-%u", arc4random()]];
    [fm removeItemAtPath:provDir error:nil];
    [fm createDirectoryAtPath:provDir withIntermediateDirectories:YES
                   attributes:@{NSFilePosixPermissions: @(0700)} error:nil];

    NSString *sshMsiName = (sshMsiPath.length && [fm fileExistsAtPath:sshMsiPath])
                              ? sshMsiPath.lastPathComponent : nil;
    BOOL hasOverride = (lang.length > 0);
    NSString *initialLang = hasOverride ? lang : @"en-US";
    NSString *inputLocale = windows_input_locale();
    if (!write_unattend_xml([provDir stringByAppendingPathComponent:@"unattend.xml"],
                            vmName, adminUser, adminPass, initialLang, inputLocale, testMode, templateMode) ||
        !write_prov_scripts(provDir, sshMsiName, templateMode == 2)) {
        [fm removeItemAtPath:provDir error:nil];
        completion([NSError errorWithDomain:@"IsoPatchMac" code:7
                     userInfo:@{NSLocalizedDescriptionKey:
                                @"failed to generate provisioning files"}]);
        return;
    }

    NSMutableArray *args = [@[
        @"build-windows",
        @"--iso",      isoURL.path ?: @"",
        @"--out",      outDiskURL.path,
        @"--signed-payload-zip", signedPayloadZip,
        @"--prov-dir", provDir,                     /* daemon-generated answer file + scripts (no password on argv) */
        @"--disk-gb",  [NSString stringWithFormat:@"%d", diskGb > 0 ? diskGb : 64],
        @"--test-mode", (testMode ? @"1" : @"0"),   /* honor the create-time choice (mirrors Windows) */
    ] mutableCopy];
    if (templateMode == 1) [args addObject:@"--template"];
    if (templateMode == 2) [args addObject:@"--resources-iso"];

    /* Pass --lang ONLY for an explicit override; without it build-windows auto-detects the ISO's
     * language and reports it via LANG: so we re-generate unattend.xml in-process below. */
    if (hasOverride)       { [args addObject:@"--lang"];       [args addObject:lang]; }
    if (netkvmZip.length)  { [args addObject:@"--netkvm-zip"]; [args addObject:netkvmZip]; }
    if (vioscsiZip.length) { [args addObject:@"--vioscsi-zip"]; [args addObject:vioscsiZip]; }
    if (sshMsiPath.length) { [args addObject:@"--ssh-msi"];    [args addObject:sshMsiPath]; }

    /* Wrap progress: intercept the LANG sentinel to re-generate unattend.xml in-process with the
     * detected language (the staging file build-windows copies in is overwritten before it stages,
     * just like the Windows backend overwrites _vhdx_staging\unattend.xml on "LANG:"). */
    IsoPatchProgress wrapped = ^(double frac, NSString *step) {
        if (frac == ISO_PATCH_PROGRESS_LANG) {
            [step writeToURL:[outDiskURL.URLByDeletingLastPathComponent URLByAppendingPathComponent:@"windows-language.txt"]
                  atomically:YES encoding:NSUTF8StringEncoding error:nil];
            if (!hasOverride) {
                (void)write_unattend_xml([provDir stringByAppendingPathComponent:@"unattend.xml"],
                                         vmName, adminUser, adminPass, step, inputLocale, testMode, templateMode);
            }
            if (progressBlock)
                progressBlock(ISO_PATCH_PROGRESS_LOG,
                              [@"Detected ISO language: " stringByAppendingString:step]);
            return;
        }
        if (progressBlock) progressBlock(frac, step);
    };

    [self runWorkerArgs:args
                     progress:wrapped
                   completion:^(NSError * _Nullable err) {
        /* unattend.xml holds the obfuscated password; drop the staging dir once the build is done. */
        [[NSFileManager defaultManager] removeItemAtPath:provDir error:nil];
        completion(err);
    }];
}

/* Mirror of ensure_ssh_msi_cached: download the OpenSSH ARM64 MSI once, cache it under
 * <Caches>/AppSandbox/, return the cached path (or nil). Blocking; the build flow runs off-main. */
static NSString *ensure_download_cached(NSString *name, NSString *urlStr, int timeout) {
    NSString *cacheDir = [[VmDir vmsRootDirectory] URLByDeletingLastPathComponent].path;
    [[NSFileManager defaultManager] createDirectoryAtPath:cacheDir
                              withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *dst = [cacheDir stringByAppendingPathComponent:name];
    if ([[NSFileManager defaultManager] fileExistsAtPath:dst]) return dst;   /* cache hit */

    __block NSData *data = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *t = [[NSURLSession sharedSession]
        dataTaskWithURL:[NSURL URLWithString:urlStr]
      completionHandler:^(NSData *d, NSURLResponse *resp, NSError *err) {
        NSInteger code = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
        if (d.length && (code == 200 || code == 0) && !err) data = d;
        dispatch_semaphore_signal(sem);
    }];
    [t resume];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout * NSEC_PER_SEC)) != 0) {
        [t cancel];
        return nil;
    }
    if (data.length && [data writeToFile:dst atomically:YES]) return dst;
    return nil;
}

+ (nullable NSTask *)stageWindowsGpuPayloadAtURL:(NSURL *)directory
                                          releaseZip:(NSString *)zip
                                           completion:(IsoPatchCompletion)completion {
    return [self runWorkerArgs:@[@"stage-windows-gpu", zip, directory.path] progress:nil
        completion:^(NSError *error) {
            dispatch_async(dispatch_get_main_queue(), ^{ completion(error); });
        }];
}

static NSString *ensure_virtio_zip_cached(NSString *name, NSString *ref) {
    NSString *url = [NSString stringWithFormat:@"https://raw.githubusercontent.com/jamesstringer90/appsandbox/%@/vendor/virtio-win/%@", ref, name];
    return ensure_download_cached(name, url, 180);
}

+ (NSString *)ensureOpenSSHMsiCached {
    return ensure_download_cached(@"OpenSSH-ARM64-v10.0.0.0.msi",
        @"https://github.com/PowerShell/Win32-OpenSSH/releases/download/"
         "10.0.0.0p2-Preview/OpenSSH-ARM64-v10.0.0.0.msi", 180);
}

+ (nullable NSString *)ensureSignedWinPayloadZipCached {
    return ensure_download_cached(@"AppSandbox-0.1.16-win-arm64.zip",
        @"https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.16/AppSandbox-0.1.16-win-arm64.zip", 300);
}

+ (void)buildUbuntuDiskWithISO:(NSURL *)isoURL
                       outDisk:(NSURL *)diskURL
                        vmName:(NSString *)name
                     adminUser:(NSString *)user
                     adminPass:(NSString *)password
                        diskGb:(int)diskGb
                    sshEnabled:(BOOL)sshEnabled
                      progress:(IsoPatchProgress)progress
                    completion:(IsoPatchCompletion)completion {
    char hash[110];
    const char *plain = password.UTF8String;
    if (!asb_linux_password_hash(plain, [password lengthOfBytesUsingEncoding:NSUTF8StringEncoding], hash, sizeof(hash))) {
        completion([NSError errorWithDomain:@"IsoPatchMac" code:1
            userInfo:@{NSLocalizedDescriptionKey: @"Could not hash the Ubuntu account password"}]);
        return;
    }
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"asb-linux-stage-XXXXXX"];
    char *staging = strdup(path.fileSystemRepresentation);
    if (!staging || !mkdtemp(staging)) {
        int code = staging ? errno : ENOMEM;
        free(staging);
        memset_s(hash, sizeof(hash), 0, sizeof(hash));
        completion([NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil]);
        return;
    }
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *directory = [files stringWithFileSystemRepresentation:staging length:strlen(staging)];
    free(staging);
    __attribute__((objc_precise_lifetime)) NSString *hostname = name.lowercaseString;
    __attribute__((objc_precise_lifetime)) NSString *timezone = NSTimeZone.localTimeZone.name;
    char locale[48];
    AsbLinuxProvisioning settings = { .user = user.UTF8String, .password_hash = hash,
        .hostname = hostname.UTF8String, .timezone = timezone.UTF8String, .ssh_enabled = sshEnabled };
    read_linux_region(&settings, locale, sizeof(locale));
    NSString *manifestPath = [directory stringByAppendingPathComponent:@"manifest.tsv"];
    int staged = asb_linux_write_manifest(directory.fileSystemRepresentation,
                                         manifestPath.fileSystemRepresentation, &settings);
    memset_s(hash, sizeof(hash), 0, sizeof(hash));
    if (staged != 0) {
        [files removeItemAtPath:directory error:nil];
        completion([NSError errorWithDomain:@"IsoPatchMac" code:1
           userInfo:@{NSLocalizedDescriptionKey: @"Could not write the Ubuntu provisioning manifest"}]);
        return;
    }
    NSString *cache = [[VmDir vmsRootDirectory] URLByDeletingLastPathComponent].path;
    NSString *resources = NSBundle.mainBundle.resourcePath;
    NSString *gpu = [resources stringByAppendingPathComponent:@"linux-gpu"];
    NSMutableArray *arguments = [@[@"build-ubuntu", @"--iso", isoURL.path, @"--out", diskURL.path,
        @"--stage", manifestPath, @"--cache-dir", cache,
        @"--tag", @ASB_LINUX_CLIENT_TAG_A, @"--disk-gb", @(diskGb).stringValue] mutableCopy];
    if ([files fileExistsAtPath:[gpu stringByAppendingPathComponent:@"driver/asb_umd12.so"]])
        [arguments addObject:@"--gpu-runtime"];
    [self runWorkerArgs:arguments
        progress:progress completion:^(NSError *err) {
            [files removeItemAtPath:directory error:nil];
            completion(err);
        }];
}

+ (nullable NSString *)ensureNetkvmZipCached {
    return ensure_virtio_zip_cached(@"netkvm-arm64.zip", @"main");
}

+ (nullable NSString *)ensureVioscsiZipCached {
    return ensure_virtio_zip_cached(@"vioscsi-arm64-0.1.302.zip", @"main");
}

#pragma mark - stage (privileged)

+ (NSString *)formatManifestForAgentDir:(NSString *)dir
                              binarySrc:(NSString *)binPath {
    /* Columns: src <TAB> dest_rel <TAB> mode_octal <TAB> owner
     * Clipboard binary + plist are staged into /Library/AppSandbox/;
     * firstboot.sh moves the plist into /Library/LaunchAgents/ on first
     * boot (same root-chown dance as the agent LaunchDaemon). */
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *clipBin = [dir stringByAppendingPathComponent:@"appsandbox-clipboard"];
    if (![fm fileExistsAtPath:clipBin])
        clipBin = [dir stringByAppendingPathComponent:@"build/appsandbox-clipboard"];
    BOOL haveClip      = [fm fileExistsAtPath:clipBin];
    NSString *clipPlist = [dir stringByAppendingPathComponent:@"com.appsandbox.clipboard.plist"];
    BOOL haveClipPlist = [fm fileExistsAtPath:clipPlist];

    NSMutableString *m = [NSMutableString stringWithFormat:
        @"%@\tLibrary/AppSandbox/appsandbox-agent\t0755\troot:wheel\n"
        @"%@/com.appsandbox.agent.plist\tLibrary/AppSandbox/com.appsandbox.agent.plist\t0644\troot:wheel\n"
        @"%@/firstboot.sh\tLibrary/AppSandbox/firstboot.sh\t0755\troot:wheel\n"
        @"%@/com.appsandbox.firstboot.plist\tLibrary/LaunchDaemons/com.appsandbox.firstboot.plist\t0644\troot:wheel\n",
        binPath, dir, dir, dir];
    NSString *tester = [binPath.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"gamepad-tester"];
    if ([fm fileExistsAtPath:tester])
        [m appendFormat:@"%@\tLibrary/AppSandbox/gamepad-tester\t0755\troot:wheel\n", tester];
    if (haveClip) {
        [m appendFormat:@"%@\tLibrary/AppSandbox/appsandbox-clipboard\t0755\troot:wheel\n",
            clipBin];
    }
    if (haveClipPlist) {
        [m appendFormat:@"%@\tLibrary/AppSandbox/com.appsandbox.clipboard.plist\t0644\troot:wheel\n",
            clipPlist];
    }
    return m;
}

+ (void)stageAgentIntoDiskAtURL:(NSURL *)diskURL
               agentResourceDir:(NSString *)agentResDir
                       adminUser:(NSString *)adminUser
                    computerName:(NSString *)computerName
                          diskGb:(int)diskGb
                     sshEnabled:(BOOL)sshEnabled
                       progress:(IsoPatchProgress)progressBlock
                     completion:(IsoPatchCompletion)completion {
    NSFileManager *fm = [NSFileManager defaultManager];

    NSString *binPath = [agentResDir stringByAppendingPathComponent:@"appsandbox-agent"];
    if (![fm fileExistsAtPath:binPath]) {
        binPath = [agentResDir stringByAppendingPathComponent:@"build/appsandbox-agent"];
    }
    if (![fm fileExistsAtPath:binPath]) {
        completion([NSError errorWithDomain:@"IsoPatchMac" code:4
                     userInfo:@{NSLocalizedDescriptionKey:
                                @"appsandbox-agent binary not found"}]);
        return;
    }

    for (NSString *name in @[@"com.appsandbox.agent.plist",
                             @"com.appsandbox.firstboot.plist",
                             @"firstboot.sh"]) {
        if (![fm fileExistsAtPath:[agentResDir stringByAppendingPathComponent:name]]) {
            completion([NSError errorWithDomain:@"IsoPatchMac" code:5
                         userInfo:@{NSLocalizedDescriptionKey:
                                    [NSString stringWithFormat:@"missing %@", name]}]);
            return;
        }
    }

    NSString *manifest = [self formatManifestForAgentDir:agentResDir binarySrc:binPath];
    NSString *manifestPath = [NSTemporaryDirectory() stringByAppendingPathComponent:
                                [NSString stringWithFormat:@"iso-patch-mac-%u.tsv", arc4random()]];

    NSError *wErr = nil;
    if (![manifest writeToFile:manifestPath atomically:YES
                      encoding:NSUTF8StringEncoding error:&wErr]) {
        completion(wErr); return;
    }
    [[NSFileManager defaultManager] setAttributes:@{NSFilePosixPermissions: @(0600)}
                                     ofItemAtPath:manifestPath error:nil];

    NSMutableArray *args = [@[
        @"stage", @"--disk", diskURL.path, @"--manifest", manifestPath,
        @"--disk-gb", [NSString stringWithFormat:@"%d", diskGb],
        @"--wait-for-user", adminUser,
    ] mutableCopy];
    if (sshEnabled) [args addObject:@"--enable-ssh"];
    if (computerName.length) {
        [args addObject:@"--computer-name"];
        [args addObject:computerName];
    }

    [self runPrivilegedArgs:args
                   progress:progressBlock
                 completion:^(NSError * _Nullable err) {
        [[NSFileManager defaultManager] removeItemAtPath:manifestPath error:nil];
        completion(err);
    }];
}

@end
