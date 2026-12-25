#import <Cocoa/Cocoa.h>
#import <Security/Security.h>
#import <Security/AuthorizationTags.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utmpx.h>
#include "audio.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

typedef struct {
    const char *name;
    const char *destination;
    mode_t mode;
} InstallFile;

static const InstallFile files[] = {
    {"appsandbox-agent", "/Library/AppSandbox/appsandbox-agent", 0755},
    {"appsandbox-clipboard", "/Library/AppSandbox/appsandbox-clipboard", 0755},
    {"com.appsandbox.agent.plist", "/Library/AppSandbox/com.appsandbox.agent.plist", 0644},
    {"com.appsandbox.clipboard.plist", "/Library/AppSandbox/com.appsandbox.clipboard.plist", 0644},
    {"com.appsandbox.agent.plist", "/Library/LaunchDaemons/com.appsandbox.agent.plist", 0644},
    {"com.appsandbox.clipboard.plist", "/Library/LaunchAgents/com.appsandbox.clipboard.plist", 0644}
};

static NSString *const live_directory = @"/Library/AppSandbox";
static NSString *const agent_plist = @"/Library/LaunchDaemons/com.appsandbox.agent.plist";
static NSString *const clipboard_plist = @"/Library/LaunchAgents/com.appsandbox.clipboard.plist";
static NSFileHandle *log_handle;
static NSString *const audio_bundle = @ASB_AUDIO_DRIVER;
static NSString *const audio_directory = @"/" ASB_AUDIO_DIRECTORY;
static BOOL elevated_child;

static NSString *path_string(const char *path)
{
    return [NSString stringWithUTF8String:path];
}

static void report(NSString *message)
{
    fprintf(stderr, "%s\n", message.UTF8String);
    if (log_handle) {
        NSData *line = [[message stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
        (void)write(log_handle.fileDescriptor, line.bytes, line.length);
        (void)fsync(log_handle.fileDescriptor);
    }
}

static int fail(NSString *message, BOOL quiet)
{
    report(message);
    if (elevated_child) {
        fprintf(stdout, "%s\n", message.UTF8String);
        fflush(stdout);
    }
    if (!quiet) {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleCritical;
        alert.messageText = @"AppSandbox VM Upgrade";
        alert.informativeText = message;
        [alert runModal];
    }
    return 1;
}

static BOOL trusted_directory(NSString *path)
{
    struct stat st;
    return lstat(path.fileSystemRepresentation, &st) == 0 && S_ISDIR(st.st_mode) &&
        st.st_uid == 0 && !(st.st_mode & 0022);
}

static BOOL installed_file(NSString *path, BOOL *exists)
{
    struct stat st;
    if (lstat(path.fileSystemRepresentation, &st) != 0) {
        *exists = NO;
        return errno == ENOENT;
    }
    *exists = YES;
    return S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 0022);
}

static BOOL copy_replace(NSString *source, NSString *destination, mode_t mode)
{
    int in = open(source.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) return NO;
    struct stat st;
    char temp[PATH_MAX];
    int n = snprintf(temp, sizeof(temp), "%s/.appsandbox-upgrade-XXXXXX",
        destination.stringByDeletingLastPathComponent.fileSystemRepresentation);
    int out = -1;
    if (fstat(in, &st) == 0 && S_ISREG(st.st_mode) && n > 0 && (size_t)n < sizeof(temp))
        out = mkstemp(temp);
    BOOL ok = out >= 0 && fcopyfile(in, out, NULL, COPYFILE_DATA) == 0 &&
        fchown(out, 0, 0) == 0 && fchmod(out, mode) == 0 && fsync(out) == 0;
    close(in);
    if (out >= 0) {
        if (close(out) != 0) ok = NO;
        if (ok) ok = rename(temp, destination.fileSystemRepresentation) == 0;
        if (!ok) unlink(temp);
    }
    return ok;
}

static NSDictionary *signing_info(NSString *path)
{
    SecStaticCodeRef code = NULL;
    CFDictionaryRef info = NULL;
    NSURL *url = [NSURL fileURLWithPath:path];
    if (SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code) != errSecSuccess)
        return nil;
    OSStatus status = SecStaticCodeCheckValidity(code, kSecCSStrictValidate | kSecCSCheckAllArchitectures, NULL);
    if (status == errSecSuccess)
        status = SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info);
    CFRelease(code);
    if (status != errSecSuccess) {
        if (info) CFRelease(info);
        return nil;
    }
    return CFBridgingRelease(info);
}

static NSString *binary_version(NSString *path)
{
    NSDictionary *info = signing_info(path)[(__bridge NSString *)kSecCodeInfoPList];
    NSString *version = info[@"CFBundleVersion"];
    if (![version isKindOfClass:NSString.class]) return nil;
    unsigned a, b, c, d;
    char extra;
    return sscanf(version.UTF8String, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 ? version : nil;
}

static BOOL verified_bundle(NSString *path)
{
    SecCodeRef running = NULL;
    SecStaticCodeRef original = NULL, staged = NULL;
    SecRequirementRef requirement = NULL;
    CFDictionaryRef original_info = NULL, staged_info = NULL;
    NSURL *url = [NSURL fileURLWithPath:path];
    BOOL valid = SecCodeCopySelf(kSecCSDefaultFlags, &running) == errSecSuccess &&
        SecCodeCheckValidity(running, kSecCSDefaultFlags, NULL) == errSecSuccess &&
        SecCodeCopyStaticCode(running, kSecCSDefaultFlags, &original) == errSecSuccess &&
        SecCodeCopyDesignatedRequirement(original, kSecCSDefaultFlags, &requirement) == errSecSuccess &&
        SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &staged) == errSecSuccess &&
        SecStaticCodeCheckValidity(staged, kSecCSStrictValidate | kSecCSCheckAllArchitectures |
            kSecCSCheckNestedCode, requirement) == errSecSuccess &&
        SecCodeCopySigningInformation(original, kSecCSSigningInformation, &original_info) == errSecSuccess &&
        SecCodeCopySigningInformation(staged, kSecCSSigningInformation, &staged_info) == errSecSuccess;
    if (valid) {
        NSDictionary *a = (__bridge NSDictionary *)original_info;
        NSDictionary *b = (__bridge NSDictionary *)staged_info;
        NSData *unique = a[(__bridge NSString *)kSecCodeInfoUnique];
        valid = unique && [unique isEqual:b[(__bridge NSString *)kSecCodeInfoUnique]];
    }
    if (staged_info) CFRelease(staged_info);
    if (original_info) CFRelease(original_info);
    if (requirement) CFRelease(requirement);
    if (staged) CFRelease(staged);
    if (original) CFRelease(original);
    if (running) CFRelease(running);
    return valid;
}

static BOOL expected_plist(NSString *path, NSString *label, NSString *program)
{
    NSDictionary *p = [NSDictionary dictionaryWithContentsOfFile:path];
    return [p[@"Label"] isEqual:label] && [p[@"ProgramArguments"] isEqual:@[program]];
}

static BOOL valid_payload(NSString *payload, NSString *version)
{
    if (!version.length || ![binary_version([payload stringByAppendingPathComponent:audio_bundle]) isEqual:version])
        return NO;
    for (size_t i = 0; i < 2; i++) {
        NSString *path = [payload stringByAppendingPathComponent:path_string(files[i].name)];
        struct stat st;
        if (lstat(path.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode) ||
            ![binary_version(path) isEqualToString:version]) return NO;
    }
    return expected_plist([payload stringByAppendingPathComponent:@"com.appsandbox.agent.plist"],
            @"com.appsandbox.agent", @"/Library/AppSandbox/appsandbox-agent") &&
        expected_plist([payload stringByAppendingPathComponent:@"com.appsandbox.clipboard.plist"],
            @"com.appsandbox.clipboard", @"/Library/AppSandbox/appsandbox-clipboard");
}

static int command(NSString *program, NSArray<NSString *> *arguments, BOOL quiet)
{
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:program];
    task.arguments = arguments;
    task.environment = @{@"PATH": @"/usr/bin:/bin:/usr/sbin:/sbin"};
    task.standardOutput = quiet ? NSFileHandle.fileHandleWithNullDevice :
        (log_handle ?: NSFileHandle.fileHandleWithStandardOutput);
    task.standardError = task.standardOutput;
    NSError *error = nil;
    if (!quiet) report([NSString stringWithFormat:@"%@ %@", program, [arguments componentsJoinedByString:@" "]]);
    if (![task launchAndReturnError:&error]) {
        if (!quiet) report(error.localizedDescription);
        return -1;
    }
    [task waitUntilExit];
    return task.terminationStatus;
}

static NSString *job_target(NSDictionary *job)
{
    return [NSString stringWithFormat:@"%@/%@", job[@"domain"], job[@"label"]];
}

static BOOL job_loaded(NSDictionary *job)
{
    return command(@"/bin/launchctl", @[@"print", job_target(job)], YES) == 0;
}

static BOOL stop_job(NSDictionary *job)
{
    if (!job_loaded(job)) return YES;
    if (command(@"/bin/launchctl", @[@"bootout", job_target(job)], NO) == 0) {
        for (unsigned i = 0; i < 50; ++i) {
            if (!job_loaded(job)) return YES;
            usleep(100000);
        }
    }
    return !job_loaded(job);
}

static BOOL start_job(NSDictionary *job)
{
    if (job_loaded(job)) return YES;
    if (![job[@"domain"] isEqual:@"system"] &&
        command(@"/bin/launchctl", @[@"print", job[@"domain"]], YES) != 0) return YES;
    return command(@"/bin/launchctl", @[@"bootstrap", job[@"domain"], job[@"plist"]], NO) == 0 &&
        job_loaded(job);
}

static NSArray<NSDictionary *> *guest_jobs(void)
{
    NSMutableOrderedSet<NSNumber *> *users = [NSMutableOrderedSet orderedSet];
    struct stat st;
    if (stat("/dev/console", &st) == 0 && st.st_uid != 0) [users addObject:@(st.st_uid)];
    setutxent();
    struct utmpx *entry;
    while ((entry = getutxent())) {
        if (entry->ut_type != USER_PROCESS) continue;
        char name[sizeof(entry->ut_user) + 1];
        memcpy(name, entry->ut_user, sizeof(entry->ut_user));
        name[sizeof(entry->ut_user)] = 0;
        struct passwd *user = getpwnam(name);
        if (user && user->pw_uid != 0) [users addObject:@(user->pw_uid)];
    }
    endutxent();
    NSMutableArray *jobs = [NSMutableArray array];
    for (NSNumber *uid in users) {
        NSString *domain = [NSString stringWithFormat:@"gui/%u", uid.unsignedIntValue];
        if (command(@"/bin/launchctl", @[@"print", domain], YES) == 0)
            [jobs addObject:@{@"domain": domain, @"label": @"com.appsandbox.clipboard", @"plist": clipboard_plist}];
    }
    [jobs addObject:@{@"domain": @"system", @"label": @"com.appsandbox.agent", @"plist": agent_plist}];
    return jobs;
}

static NSString *inventory(NSString *payload, NSString *target, BOOL *current, BOOL *compatible)
{
    NSFileManager *fm = NSFileManager.defaultManager;
    *current = YES;
    *compatible = YES;
    NSMutableString *table = [NSMutableString stringWithFormat:@"%-26s  %-18s  %s\n", "Component", "Installed", "Package"];
    for (size_t i = 0; i < 2; i++) {
        NSString *name = path_string(files[i].name);
        NSString *path = path_string(files[i].destination);
        NSString *version = binary_version(path);
        if (!version && [fm contentsEqualAtPath:path andPath:[payload stringByAppendingPathComponent:name]])
            version = target;
        if (![version isEqual:target]) *current = NO;
        if (version && [version compare:target options:NSNumericSearch] == NSOrderedDescending)
            *compatible = NO;
        NSString *shown = version ?: ([fm fileExistsAtPath:path] ? @"Unknown (legacy)" : @"Not installed");
        [table appendFormat:@"%-26s  %-18s  %s\n", name.UTF8String, shown.UTF8String, target.UTF8String];
    }
    NSString *audio = binary_version([audio_directory stringByAppendingPathComponent:audio_bundle]);
    if (![audio isEqual:target]) *current = NO;
    if (audio && [audio compare:target options:NSNumericSearch] == NSOrderedDescending) *compatible = NO;
    [table appendFormat:@"%-26s  %-18s  %s\n", audio_bundle.UTF8String,
        (audio ?: @"Not installed").UTF8String, target.UTF8String];
    BOOL definitions_current = YES;
    for (size_t i = 2; i < COUNT(files); i++) {
        NSString *src = [payload stringByAppendingPathComponent:path_string(files[i].name)];
        NSDictionary *expected = [NSDictionary dictionaryWithContentsOfFile:src];
        NSDictionary *installed = [NSDictionary dictionaryWithContentsOfFile:path_string(files[i].destination)];
        if (![installed isEqual:expected]) definitions_current = NO;
    }
    if (!definitions_current) *current = NO;
    [table appendFormat:@"%-26s  %-18s  %s\n", "Launchd definitions",
        definitions_current ? "Current" : "Different", "Included"];
    return table;
}

static BOOL confirm(NSString *table, BOOL current)
{
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = current ? @"AppSandbox is already up to date" : @"AppSandbox VM Upgrade";
    alert.informativeText = current
        ? @"Reinstall the current AppSandbox guest integration in this VM. Your apps, files and settings will be preserved. Save your work before the VM restarts."
        : @"Update this VM's AppSandbox guest integration to the version included in this package. Your apps, files and settings will be preserved. Save your work before the VM restarts.";
    NSTextField *field = [NSTextField wrappingLabelWithString:table];
    field.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    field.selectable = YES;
    field.frame = NSMakeRect(0, 0, 470, 78);
    alert.accessoryView = field;
    NSButton *cancel = [alert addButtonWithTitle:@"Cancel"];
    cancel.keyEquivalent = @"\033";
    [alert addButtonWithTitle:current ? @"Force reinstall and restart" : @"Install and restart"].keyEquivalent = @"";
    alert.window.defaultButtonCell = (NSButtonCell *)cancel.cell;
    return [alert runModal] == NSAlertSecondButtonReturn;
}

static int elevate(BOOL force)
{
    AuthorizationRef authorization = NULL;
    FILE *pipe = NULL;
    OSStatus status = AuthorizationCreate(NULL, NULL, kAuthorizationFlagDefaults, &authorization);
    if (status == errAuthorizationSuccess) {
        AuthorizationItem item = { kAuthorizationRightExecute, 0, NULL, 0 };
        AuthorizationRights rights = { 1, &item };
        status = AuthorizationCopyRights(authorization, &rights, NULL,
            kAuthorizationFlagInteractionAllowed | kAuthorizationFlagExtendRights, NULL);
    }
    if (status == errAuthorizationSuccess) {
        char *args[] = { "--elevated", "--yes", force ? "--force" : NULL, NULL };
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        status = AuthorizationExecuteWithPrivileges(authorization, NSBundle.mainBundle.executablePath.fileSystemRepresentation,
            kAuthorizationFlagDefaults, args, &pipe);
#pragma clang diagnostic pop
    }
    if (authorization) AuthorizationFree(authorization, kAuthorizationFlagDefaults);
    if (status == errAuthorizationCanceled) return 0;
    if (status != errAuthorizationSuccess || !pipe)
        return fail(@"Could not obtain administrator authorization.", NO);
    NSMutableData *response = [NSMutableData data];
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), pipe)) > 0)
        [response appendBytes:buf length:n];
    fclose(pipe);
    NSString *message = [[NSString alloc] initWithData:response encoding:NSUTF8StringEncoding];
    if ([message isEqualToString:@"ok\n"]) return 0;
    return fail(message.length ? message : @"The upgrade did not complete.", NO);
}

static int install_upgrade(BOOL quiet, BOOL force)
{
    NSFileManager *fm = NSFileManager.defaultManager;
    NSBundle *bundle = NSBundle.mainBundle;
    NSString *payload = [bundle.resourcePath stringByAppendingPathComponent:@"agent_mac"];
    NSString *target = [bundle objectForInfoDictionaryKey:@"CFBundleVersion"];
    NSString *audio = [audio_directory stringByAppendingPathComponent:audio_bundle];
    BOOL have_audio = [fm fileExistsAtPath:audio];
    if (!trusted_directory(@"/Library/Audio") || !trusted_directory(@"/Library/Audio/Plug-Ins") ||
        !trusted_directory(audio_directory) || (have_audio && !trusted_directory(audio)))
        return fail(@"The audio plug-in directory has unexpected ownership or type.", quiet);
    BOOL existed[COUNT(files)] = {0}, changed[COUNT(files)] = {0};
    if (!trusted_directory(@"/Library") || !trusted_directory(live_directory) ||
        !trusted_directory(@"/Library/LaunchDaemons") || !trusted_directory(@"/Library/LaunchAgents"))
        return fail(@"No compatible installed AppSandbox macOS guest was found.", quiet);
    for (size_t i = 0; i < COUNT(files); i++)
        if (!installed_file(path_string(files[i].destination), &existed[i]))
            return fail(@"The installed AppSandbox files have unexpected ownership or type.", quiet);
    if (!existed[0] || !existed[4] ||
        !expected_plist(agent_plist, @"com.appsandbox.agent", @"/Library/AppSandbox/appsandbox-agent"))
        return fail(@"No compatible installed AppSandbox macOS guest was found.", quiet);
    if (existed[5] && !expected_plist(clipboard_plist, @"com.appsandbox.clipboard", @"/Library/AppSandbox/appsandbox-clipboard"))
        return fail(@"The installed clipboard service configuration is unexpected.", quiet);
    if (!valid_payload(payload, target))
        return fail(@"The upgrade package is incomplete or has invalid component versions.", quiet);

    BOOL root = geteuid() == 0;
    int lock = -1;
    if (root) {
        NSString *lock_path = [live_directory stringByAppendingPathComponent:@".upgrade.lock"];
        lock = open(lock_path.fileSystemRepresentation, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
            if (lock >= 0) close(lock);
            return fail(@"Another AppSandbox upgrade is already running.", quiet);
        }
    }
    BOOL current, compatible;
    NSString *table = inventory(payload, target, &current, &compatible);
    if (!compatible) {
        if (lock >= 0) close(lock);
        return fail(@"This package is older than an installed AppSandbox component.", quiet);
    }
    if (!root) return confirm(table, current) ? elevate(current) : 0;
    if (current && !force) {
        close(lock);
        return 0;
    }
    char work_template[] = "/Library/AppSandbox/upgrade-XXXXXX";
    if (!mkdtemp(work_template)) {
        close(lock);
        return fail(@"Could not create a private upgrade directory.", quiet);
    }
    NSString *work = path_string(work_template);
    NSString *staged = [work stringByAppendingPathComponent:@"Upgrade.app"];
    NSString *backup = [work stringByAppendingPathComponent:@"backup"];
    NSString *log_path = [work stringByAppendingPathComponent:@"upgrade.log"];
    if (![fm createFileAtPath:log_path contents:nil attributes:@{NSFilePosixPermissions:@0600}] ||
        !(log_handle = [NSFileHandle fileHandleForWritingAtPath:log_path])) {
        close(lock);
        return fail(@"Could not create the upgrade log.", quiet);
    }
    report(table);
    if (current) report(@"Force reinstalling all applicable components at the same version.");
    NSError *error = nil;
    int result = 1;
    BOOL restored = YES, restart = NO, replaced_audio = NO;
    NSString *new_audio = [work stringByAppendingPathComponent:audio_bundle];
    NSArray<NSDictionary *> *jobs = nil;
    NSMutableArray<NSDictionary *> *stopped = [NSMutableArray array];
    NSMutableArray<NSDictionary *> *started = [NSMutableArray array];
    NSString *message = @"Could not verify the staged upgrade package.";
    if (![fm copyItemAtPath:bundle.bundlePath toPath:staged error:&error] || !verified_bundle(staged))
        goto done;
    payload = [staged stringByAppendingPathComponent:@"Contents/Resources/agent_mac"];
    if (!valid_payload(payload, target) ||
        ![fm createDirectoryAtPath:backup withIntermediateDirectories:NO attributes:@{NSFilePosixPermissions:@0700} error:&error])
        goto done;

    message = @"Could not stage the audio driver.";
    for (size_t i = 0; i < COUNT(asb_audio_files); ++i) {
        NSString *relative = @(asb_audio_files[i].path);
        NSString *destination = [new_audio stringByAppendingPathComponent:relative];
        if (![fm createDirectoryAtPath:destination.stringByDeletingLastPathComponent
            withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions:@0755} error:&error] ||
            !copy_replace([[payload stringByAppendingPathComponent:audio_bundle] stringByAppendingPathComponent:relative],
                          destination, asb_audio_files[i].mode)) goto done;
    }
    if (![binary_version(new_audio) isEqual:target]) goto done;

    message = @"Could not back up the installed guest components.";
    for (size_t i = 0; i < COUNT(files); i++) {
        NSString *path = path_string(files[i].destination);
        if (!installed_file(path, &existed[i])) goto done;
        if (existed[i] && !copy_replace(path, [backup stringByAppendingPathComponent:[NSString stringWithFormat:@"%zu", i]], files[i].mode))
            goto done;
    }
    jobs = guest_jobs();
    message = @"Could not stop the AppSandbox guest services.";
    for (NSDictionary *job in jobs) {
        if (!job_loaded(job)) continue;
        [stopped addObject:job];
        if (!stop_job(job)) goto rollback;
    }
    message = @"Could not replace an installed guest component.";
    for (size_t i = 0; i < COUNT(files); i++) {
        if (!copy_replace([payload stringByAppendingPathComponent:path_string(files[i].name)],
                path_string(files[i].destination), files[i].mode)) goto rollback;
        changed[i] = YES;
    }
    message = @"Could not replace the audio driver.";
    if (renamex_np(new_audio.fileSystemRepresentation, audio.fileSystemRepresentation,
                   have_audio ? RENAME_SWAP : RENAME_EXCL) != 0) goto rollback;
    replaced_audio = YES;
    message = @"Could not restart the upgraded guest services.";
    for (NSDictionary *job in [jobs reverseObjectEnumerator]) {
        [started addObject:job];
        if (!start_job(job)) goto rollback;
    }
    report(@"Installation complete. Restarting macOS immediately.");
    result = 0;
    restart = YES;
    goto done;

rollback:
    report(message);
    for (NSDictionary *job in started)
        if (!stop_job(job)) restored = NO;
    if (replaced_audio && renamex_np(audio.fileSystemRepresentation, new_audio.fileSystemRepresentation,
                                     have_audio ? RENAME_SWAP : RENAME_EXCL) != 0) restored = NO;
    for (size_t i = 0; i < COUNT(files); i++) {
        if (!changed[i]) continue;
        NSString *path = path_string(files[i].destination);
        if (existed[i]) {
            if (!copy_replace([backup stringByAppendingPathComponent:[NSString stringWithFormat:@"%zu", i]], path, files[i].mode))
                restored = NO;
        } else if (unlink(path.fileSystemRepresentation) != 0 && errno != ENOENT) restored = NO;
    }
    for (NSDictionary *job in [stopped reverseObjectEnumerator])
        if (!start_job(job)) restored = NO;
    report(restored ? @"Previous components restored." : @"Recovery incomplete; keep the backup and log.");

done:
    if (result == 0 || restored) {
        [fm removeItemAtPath:staged error:nil];
        [fm removeItemAtPath:backup error:nil];
    }
    close(lock);
    if (restart && command(@"/sbin/shutdown", @[@"-r", @"now"], NO) != 0) {
        result = 1;
        message = @"Installation completed, but macOS could not restart. Restart the VM manually.";
    }
    if (result != 0) report(message);
    [log_handle closeFile];
    log_handle = nil;
    if (result != 0)
        return fail([NSString stringWithFormat:@"%@\nLog: %@", message, log_path], quiet);
    return 0;
}

int main(int argc, char *argv[])
{
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--verify-package")) {
            NSBundle *bundle = NSBundle.mainBundle;
            NSString *payload = [bundle.resourcePath stringByAppendingPathComponent:@"agent_mac"];
            NSString *version = [bundle objectForInfoDictionaryKey:@"CFBundleVersion"];
            if (verified_bundle(bundle.bundlePath) && valid_payload(payload, version)) return 0;
            return fail(@"The upgrade package signature or component versions could not be verified.", YES);
        }
        BOOL quiet = NO, force = NO, elevated = NO;
        for (int i = 1; i < argc; i++) {
            if (!quiet && !strcmp(argv[i], "--yes")) quiet = YES;
            else if (!force && !strcmp(argv[i], "--force")) force = YES;
            else if (!elevated && !strcmp(argv[i], "--elevated")) elevated = YES;
            else return 1;
        }
        if (!quiet && geteuid() != 0) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            [NSApp activateIgnoringOtherApps:YES];
        }
        if (geteuid() != 0 && (quiet || elevated)) return fail(@"Run the upgrade as an administrator.", quiet);
        if (geteuid() == 0 && !quiet) return fail(@"Run the upgrade with --yes as an administrator.", YES);
        if (elevated) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            AuthorizationRef authorization = NULL;
            if (AuthorizationCopyPrivilegedReference(&authorization, 0) == errAuthorizationSuccess)
                AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);
#pragma clang diagnostic pop
        }
        elevated_child = elevated;
        int result = install_upgrade(quiet, force);
        if (elevated_child && result == 0) {
            fputs("ok\n", stdout);
            fflush(stdout);
        }
        return result;
    }
}
