#define __STDC_WANT_LIB_EXT1__ 1
#import "iso_patch_mac.h"
#include "linux_deps.h"
#include "linux_provision.h"
#include "../../tools/agent_mac/audio.h"
#import "vm_dir.h"               /* AppSandbox support root (sibling of VMs/) for the driver cache */
#import "asb_network_mac.h"
#import <Carbon/Carbon.h>
#include <pwd.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#import "../../tools/provision/win_provision.h"  /* shared answer-file generator (same source the Windows backend uses) */


typedef struct {
    const char *name;
    unsigned language, klid;
    const char *layout, *variant;
} MacKeyboardLayout;

static const MacKeyboardLayout *keyboard_layout_for_source(NSString *sourceID) {
    NSString *prefix = @"com.apple.keylayout.";
    if (![sourceID hasPrefix:prefix]) return NULL;
    static const MacKeyboardLayout layouts[] = {
        { "ABC", 0x0409, 0x00000409, "us", "mac" },
        { "ABC-India", 0x4009, 0x00004009, NULL, NULL },
        { "Albanian", 0x041c, 0x0000041c, NULL, NULL },
        { "Arabic", 0x0401, 0x00000401, "ara", "mac" },
        { "Arabic-AZERTY", 0x0401, 0x00020401, NULL, NULL },
        { "Arabic-NorthAfrica", 0x0401, 0x00020401, NULL, NULL },
        { "Arabic-QWERTY", 0x0401, 0x00000401, NULL, NULL },
        { "ArabicPC", 0x0401, 0x00000401, NULL, NULL },
        { "Australian", 0x0c09, 0x00000409, NULL, NULL },
        { "Austrian", 0x0c07, 0x00000407, "at", "mac" },
        { "Azeri", 0x042c, 0x0000042c, NULL, NULL },
        { "Bangla", 0x0445, 0x00000445, NULL, NULL },
        { "Belgian", 0x0813, 0x00000813, NULL, NULL },
        { "Brazilian", 0x0416, 0x00000416, NULL, NULL },
        { "Brazilian-ABNT2", 0x0416, 0x00010416, NULL, NULL },
        { "British", 0x0809, 0x00000809, "gb", "mac" },
        { "British-PC", 0x0809, 0x00000809, NULL, NULL },
        { "Bulgarian", 0x0402, 0x00030402, NULL, NULL },
        { "Bulgarian-Phonetic", 0x0402, 0x00020402, NULL, NULL },
        { "Byelorussian", 0x0423, 0x00000423, NULL, NULL },
        { "Canadian", 0x1009, 0x00000409, NULL, NULL },
        { "Canadian-CSA", 0x0c0c, 0x00011009, NULL, NULL },
        { "CanadianFrench-PC", 0x0c0c, 0x00001009, NULL, NULL },
        { "Colemak", 0x0409, 0x00060409, NULL, NULL },
        { "Croatian", 0x041a, 0x0000041a, NULL, NULL },
        { "Croatian-PC", 0x041a, 0x0000041a, NULL, NULL },
        { "Czech", 0x0405, 0x00000405, NULL, NULL },
        { "Czech-QWERTY", 0x0405, 0x00010405, NULL, NULL },
        { "Danish", 0x0406, 0x00000406, "dk", "mac" },
        { "Devanagari", 0x0439, 0x00000439, NULL, NULL },
        { "Dutch", 0x0413, 0x00000413, "nl", "mac" },
        { "Dvorak", 0x0409, 0x00010409, "us", "dvorak-mac" },
        { "Dvorak-Left", 0x0409, 0x00030409, NULL, NULL },
        { "DVORAK-QWERTYCMD", 0x0409, 0x00010409, NULL, NULL },
        { "Dvorak-Right", 0x0409, 0x00040409, NULL, NULL },
        { "Estonian", 0x0425, 0x00000425, NULL, NULL },
        { "Finnish", 0x040b, 0x0000040b, "fi", "mac" },
        { "French", 0x040c, 0x0000040c, "fr", "mac" },
        { "French-PC", 0x040c, 0x0000040c, NULL, NULL },
        { "Georgian-QWERTY", 0x0437, 0x00010437, NULL, NULL },
        { "German", 0x0407, 0x00000407, "de", "mac" },
        { "German-DIN-2137", 0x0407, 0x00000407, NULL, NULL },
        { "Greek", 0x0408, 0x00000408, NULL, NULL },
        { "GreekPolytonic", 0x0408, 0x00060408, NULL, NULL },
        { "Gujarati", 0x0447, 0x00000447, NULL, NULL },
        { "Gurmukhi", 0x0446, 0x00000446, NULL, NULL },
        { "Hebrew", 0x040d, 0x0000040d, NULL, NULL },
        { "Hebrew-PC", 0x040d, 0x0000040d, NULL, NULL },
        { "Hebrew-QWERTY", 0x040d, 0x0000040d, "il", "phonetic" },
        { "Hungarian", 0x040e, 0x0000040e, NULL, NULL },
        { "Hungarian-QWERTY", 0x040e, 0x0001040e, NULL, NULL },
        { "Icelandic", 0x040f, 0x0000040f, "is", "mac" },
        { "Irish", 0x1809, 0x00001809, NULL, NULL },
        { "Italian", 0x0410, 0x00000410, "it", "mac" },
        { "Italian-Pro", 0x0410, 0x00000410, NULL, NULL },
        { "Kannada", 0x044b, 0x0000044b, NULL, NULL },
        { "Kazakh", 0x043f, 0x0000043f, NULL, NULL },
        { "LatinAmerican", 0x080a, 0x0000080a, NULL, NULL },
        { "Latvian", 0x0426, 0x00010426, NULL, NULL },
        { "Lithuanian", 0x0427, 0x00010427, NULL, NULL },
        { "Malayalam", 0x044c, 0x0000044c, NULL, NULL },
        { "Nepali", 0x0461, 0x00000461, NULL, NULL },
        { "Norwegian", 0x0414, 0x00000414, "no", "mac" },
        { "Persian", 0x0429, 0x00000429, NULL, NULL },
        { "Persian-ISIRI2901", 0x0429, 0x00050429, NULL, NULL },
        { "Polish", 0x0415, 0x00010415, NULL, NULL },
        { "PolishPro", 0x0415, 0x00000415, NULL, NULL },
        { "Portuguese", 0x0816, 0x00000816, "pt", "mac" },
        { "Romanian", 0x0418, 0x00020418, NULL, NULL },
        { "Romanian-Standard", 0x0418, 0x00010418, NULL, NULL },
        { "Russian", 0x0419, 0x00000419, "ru", "mac" },
        { "Russian-Phonetic", 0x0419, 0x00020419, "ru", "phonetic" },
        { "RussianWin", 0x0419, 0x00000419, NULL, NULL },
        { "Serbian", 0x0c1a, 0x00000c1a, NULL, NULL },
        { "Serbian-Latin", 0x081a, 0x0000081a, NULL, NULL },
        { "Sinhala", 0x045b, 0x0000045b, NULL, NULL },
        { "Slovak", 0x041b, 0x0000041b, NULL, NULL },
        { "Slovak-QWERTY", 0x041b, 0x0001041b, NULL, NULL },
        { "Slovenian", 0x0424, 0x00000424, NULL, NULL },
        { "Spanish", 0x0c0a, 0x0000040a, NULL, NULL },
        { "Spanish-ISO", 0x0c0a, 0x0000040a, NULL, NULL },
        { "Swedish", 0x041d, 0x0000041d, "se", "mac" },
        { "Swedish-Pro", 0x041d, 0x0000041d, NULL, NULL },
        { "SwissFrench", 0x100c, 0x0000100c, "ch", "fr_mac" },
        { "SwissGerman", 0x0807, 0x00000807, "ch", "de_mac" },
        { "Telugu", 0x044a, 0x0000044a, NULL, NULL },
        { "Thai", 0x041e, 0x0000041e, NULL, NULL },
        { "Thai-PattaChote", 0x041e, 0x0001041e, NULL, NULL },
        { "Turkish", 0x041f, 0x0001041f, NULL, NULL },
        { "Turkish-QWERTY", 0x041f, 0x0000041f, NULL, NULL },
        { "Turkish-QWERTY-PC", 0x041f, 0x0000041f, NULL, NULL },
        { "Turkish-Standard", 0x041f, 0x0001041f, NULL, NULL },
        { "Ukrainian", 0x0422, 0x00000422, "ua", "macOS" },
        { "Ukrainian-PC", 0x0422, 0x00000422, NULL, NULL },
        { "Urdu", 0x0420, 0x00000420, NULL, NULL },
        { "US", 0x0409, 0x00000409, "us", "mac" },
        { "USExtended", 0x0409, 0x00020409, NULL, NULL },
        { "USInternational-PC", 0x0409, 0x00020409, NULL, NULL },
        { "Vietnamese", 0x042a, 0x0000042a, NULL, NULL },
    };
    const char *name = [sourceID substringFromIndex:prefix.length].UTF8String;
    for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); ++i)
        if (!strcmp(name, layouts[i].name)) return &layouts[i];
    return NULL;
}

static NSString *windows_input_locale_for_source(NSString *sourceID) {
    const MacKeyboardLayout *key = keyboard_layout_for_source(sourceID);
    if (key) return [NSString stringWithFormat:@"%04x:%08x", key->language, key->klid];
    if ([sourceID isEqualToString:@"com.apple.inputmethod.TCIM.Cangjie"])
        return @"0404:{531FDEBF-9B4C-4A43-A2AA-960E8FCDC732}{4BDF9F03-C7D3-11D4-B2AB-0080C882687E}";
    if ([sourceID isEqualToString:@"com.apple.inputmethod.TCIM.Sucheng"])
        return @"0404:{531FDEBF-9B4C-4A43-A2AA-960E8FCDC732}{6024B45F-5C54-11D4-B921-0080C882687E}";
    if ([sourceID hasPrefix:@"com.apple.inputmethod.Kotoeri."]) return @"ja-JP";
    if ([sourceID hasPrefix:@"com.apple.inputmethod.Korean."]) return @"ko-KR";
    if ([sourceID hasPrefix:@"com.apple.inputmethod.SCIM."]) return @"zh-CN";
    if ([sourceID hasPrefix:@"com.apple.inputmethod.TCIM."]) return @"zh-TW";
    return nil;
}

static NSDictionary *desktop_preferences(void) {
    uid_t uid = VmDir.ownerUID;
    if (geteuid() != 0 || !uid) return nil;
    struct passwd *owner = getpwuid(uid);
    if (!owner || !owner->pw_dir || !owner->pw_dir[0]) return nil;
    NSURL *preferences = [NSURL fileURLWithPath:
        [@(owner->pw_dir) stringByAppendingPathComponent:@"Library/Preferences/.GlobalPreferences.plist"]];
    return [NSDictionary dictionaryWithContentsOfURL:preferences error:nil];
}

static void read_linux_region(AsbLinuxProvisioning *settings, char *locale, size_t capacity, NSString *sourceID) {
    id desktopLocale = getuid() == 0 ? desktop_preferences()[@"AppleLocale"] : nil;
    NSString *identifier = [desktopLocale isKindOfClass:NSString.class] && [desktopLocale length]
        ? desktopLocale : NSLocale.currentLocale.localeIdentifier;
    NSDictionary *parts = [NSLocale componentsFromLocaleIdentifier:identifier];
    NSMutableArray<NSString *> *tag = [NSMutableArray array];
    for (NSString *key in @[NSLocaleLanguageCode, NSLocaleScriptCode, NSLocaleCountryCode])
        if ([parts[key] length]) [tag addObject:parts[key]];
    asb_linux_locale_from_tag([tag componentsJoinedByString:@"-"].UTF8String, locale, capacity);
    settings->locale = locale;
    if (!sourceID.length) return;

    const MacKeyboardLayout *key = keyboard_layout_for_source(sourceID);
    const char *layout = NULL, *variant = "";
    if (key) {
        if (key->layout) {
            layout = key->layout;
            variant = key->variant;
            if (!strcmp(layout, "us") && KBGetLayoutType(LMGetKbdType()) == kKeyboardISO)
                variant = !strcmp(variant, "dvorak-mac") ? "dvorak-mac-iso" : "mac-iso";
        } else {
            layout = asb_linux_xkb_layout(key->klid, &variant);
        }
    }
    const char *inputMethod = NULL;
    NSDictionary *filter = @{ (__bridge NSString *)kTISPropertyInputSourceID: sourceID };
    NSArray *sources = key ? nil : CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)filter, true));
    TISInputSourceRef source = (__bridge TISInputSourceRef)sources.firstObject;
    CFTypeRef type = source ? TISGetInputSourceProperty(source, kTISPropertyInputSourceType) : NULL;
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
}

@implementation IsoPatchMac

+ (NSString *)currentKeyboardSourceID {
    uid_t uid = VmDir.ownerUID;
    if (geteuid() == 0 && uid != 0) {
        NSTask *task = [NSTask new];
        NSPipe *output = [NSPipe pipe];
        task.launchPath = @"/bin/launchctl";
        task.arguments = @[@"asuser", [NSString stringWithFormat:@"%u", uid], @"/usr/bin/sudo", @"-n", @"-H",
                           @"-u", [NSString stringWithFormat:@"#%u", uid], @"--",
                           NSBundle.mainBundle.executablePath, @"--keyboard-source"];
        task.standardOutput = output;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        task.terminationHandler = ^(NSTask *finished) { dispatch_semaphore_signal(done); };
        if ([task launchAndReturnError:nil]) {
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC))) {
                [task terminate];
            } else if (task.terminationStatus == 0) {
                NSData *data = output.fileHandleForReading.readDataToEndOfFile;
                NSString *identifier = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
                if (identifier.length) return identifier;
            }
        }
        NSLog(@"Could not read the desktop user's keyboard source. Using guest defaults.");
        return @"";
    }
    TISInputSourceRef source = TISCopyCurrentKeyboardInputSource();
    if (!source) return @"";
    NSString *identifier = (__bridge NSString *)TISGetInputSourceProperty(source, kTISPropertyInputSourceID);
    CFRelease(source);
    return identifier ?: @"";
}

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
                 keyboardSource:(NSString *)sourceID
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
    NSString *inputLocale = windows_input_locale_for_source(sourceID);
    if (sourceID.length && !inputLocale)
        NSLog(@"Windows keyboard: no input profile mapping for %@", sourceID);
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
        @"--out",      outDiskURL.path,
        @"--signed-payload-zip", signedPayloadZip,
        @"--prov-dir", provDir,                     /* daemon-generated answer file + scripts (no password on argv) */
        @"--disk-gb",  [NSString stringWithFormat:@"%d", diskGb > 0 ? diskGb : 64],
        @"--test-mode", (testMode ? @"1" : @"0"),   /* honor the create-time choice (mirrors Windows) */
    ] mutableCopy];
    if (isoURL) [args addObjectsFromArray:@[@"--iso", isoURL.path]];
    else if (templateMode != 2) {
        [args addObjectsFromArray:@[@"--cache-dir", [VmDir vmsRootDirectory].URLByDeletingLastPathComponent.path]];
        NSDictionary *preferences = desktop_preferences();
        NSArray *languages = preferences[@"AppleLanguages"];
        if (![languages isKindOfClass:NSArray.class] || !languages.count) {
            id locale = preferences[@"AppleLocale"];
            languages = [locale isKindOfClass:NSString.class] && [locale length] ? @[locale] : NSLocale.preferredLanguages;
        }
        for (NSString *tag in languages)
            if ([tag isKindOfClass:NSString.class] && tag.length)
                [args addObjectsFromArray:@[@"--preferred-language", tag]];
    }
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
                              [@"Detected image language: " stringByAppendingString:step]);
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
    return ensure_download_cached(@"AppSandbox-0.1.21-win-arm64.zip",
        @"https://github.com/jamesstringer90/appsandbox/releases/download/v0.1.21/AppSandbox-0.1.21-win-arm64.zip", 300);
}

+ (void)buildLinuxDiskWithISO:(NSURL *)isoURL
                       omarchy:(BOOL)omarchy
                       outDisk:(NSURL *)diskURL
                        vmName:(NSString *)name
                     adminUser:(NSString *)user
                     adminPass:(NSString *)password
                        diskGb:(int)diskGb
                    sshEnabled:(BOOL)sshEnabled
                keyboardSource:(NSString *)sourceID
                      progress:(IsoPatchProgress)progress
                    completion:(IsoPatchCompletion)completion {
    char hash[110];
    const char *plain = password.UTF8String;
    if (!asb_linux_password_hash(plain, [password lengthOfBytesUsingEncoding:NSUTF8StringEncoding], hash, sizeof(hash))) {
        completion([NSError errorWithDomain:@"IsoPatchMac" code:1
            userInfo:@{NSLocalizedDescriptionKey: @"Could not hash the Linux account password"}]);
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
    read_linux_region(&settings, locale, sizeof(locale), sourceID);
    NSString *manifestPath = [directory stringByAppendingPathComponent:@"manifest.tsv"];
    int staged = asb_linux_write_manifest(directory.fileSystemRepresentation,
                                         manifestPath.fileSystemRepresentation, &settings);
    memset_s(hash, sizeof(hash), 0, sizeof(hash));
    if (staged != 0) {
        [files removeItemAtPath:directory error:nil];
        completion([NSError errorWithDomain:@"IsoPatchMac" code:1
           userInfo:@{NSLocalizedDescriptionKey: @"Could not write the Linux provisioning manifest"}]);
        return;
    }
    NSString *cache = [[VmDir vmsRootDirectory] URLByDeletingLastPathComponent].path;
    NSString *resources = NSBundle.mainBundle.resourcePath;
    NSString *gpu = [resources stringByAppendingPathComponent:@"linux-gpu"];
    NSMutableArray *arguments = [@[@"build-ubuntu", @"--out", diskURL.path,
        @"--stage", manifestPath, @"--cache-dir", cache,
        @"--tag", @ASB_LINUX_CLIENT_TAG_A, @"--disk-gb", @(diskGb).stringValue] mutableCopy];
    if (isoURL) [arguments addObjectsFromArray:@[@"--iso", isoURL.path]];
    if (omarchy) [arguments addObject:@"--omarchy"];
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
    for (size_t i = 0; i < sizeof(asb_audio_files) / sizeof(asb_audio_files[0]); ++i) {
        NSString *relative = [@ASB_AUDIO_DRIVER stringByAppendingPathComponent:@(asb_audio_files[i].path)];
        [m appendFormat:@"%@/%@\t%s/%@\t%04o\troot:wheel\n",
            dir, relative, ASB_AUDIO_DIRECTORY, relative, asb_audio_files[i].mode];
    }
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
                  keyboardSource:(NSString *)sourceID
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
    if (sourceID.length) [args addObjectsFromArray:@[@"--keyboard-source", sourceID]];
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
