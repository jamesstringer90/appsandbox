
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include "engine/bcd_patch.h"
#import <Virtualization/Virtualization.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/xattr.h>
#include <pwd.h>
#include <grp.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/wait.h>
#include <crt_externs.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <copyfile.h>
#include <errno.h>
#include <limits.h>
#include "engine/gpt.h"
#include "engine/fat32.h"
#include "engine/win_disk.h"               /* from-scratch Windows-disk builder (apply WIM + stage) */
#include "engine/wim.h"                    /* WIM XML reader -> install image's default UI language */
#include "../provision/win_provision.h"    /* shared unattend/setup.cmd/SetupComplete.cmd generators */
#include "../iso-patch/ubuntu_root.h"
#include "../iso-patch/omarchy_media.h"
#include "../iso-patch/image_cache.h"
#include "../iso-patch/ubuntu_archive.h"
#include "../iso-patch/prefetch_build_deps.h"
#include "../iso-patch/prefetch_repo.h"
#include "../iso-patch/prefetch_wsl_deps.h"
#include "../iso-patch/target_arch.h"
#include "../iso-patch/windows_media.h"
#include "../../src/core/linux_deps.h"

/* ---- stdout protocol helpers ---- */

static volatile sig_atomic_t g_cancelled;
static pthread_mutex_t g_cancel_exit_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local BOOL g_cleaning_up;

static void cancel_on_signal(int sig) {
    (void)sig;
    __atomic_store_n(&g_cancelled, 1, __ATOMIC_RELAXED);
}

static void check_cancelled(void) {
    if (g_cleaning_up || !__atomic_load_n(&g_cancelled, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g_cancel_exit_lock);
    g_cleaning_up = YES;
    fprintf(stdout, "ERROR:VM creation cancelled\n");
    fflush(stdout);
    exit(130);
}

static void emit(NSString *prefix, NSString *msg) {
    check_cancelled();
    fprintf(stdout, "%s:%s\n", prefix.UTF8String, msg.UTF8String);
    fflush(stdout);
}
static void emit_status(NSString *msg)   { emit(@"STATUS",   msg); }
static void emit_progress(int pct, NSString *step) {
    check_cancelled();
    fprintf(stdout, "PROGRESS:%d:%s\n", pct, step.UTF8String);
    fflush(stdout);
}
static void emit_log(NSString *msg)      { emit(@"LOG",      msg); }
static void emit_lang(NSString *tag)     { emit(@"LANG",     tag); }   /* detected ISO language (mirrors Windows iso-patch.c) */
static void emit_done(NSString *path)    { emit(@"DONE",     path); }
static void emit_error(NSString *msg)    { emit(@"ERROR",    msg); }

/* ---- Subprocess runner ---- */

static int run_tool_to_fd(NSString *launchPath, NSArray<NSString *> *args, int outputFD,
                          NSString **stdoutStr, NSString **stderrStr) {
    check_cancelled();
    char **argv = calloc(args.count + 2, sizeof(char *));
    if (!argv) {
        if (stderrStr) *stderrStr = @"Cannot allocate tool arguments";
        return -1;
    }
    argv[0] = (char *)launchPath.fileSystemRepresentation;
    for (NSUInteger i = 0; i < args.count; ++i) argv[i + 1] = (char *)args[i].UTF8String;
    NSPipe *outPipe = outputFD < 0 ? [NSPipe pipe] : nil;
    NSPipe *errPipe = [NSPipe pipe];
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc != 0) {
        free(argv);
        if (stderrStr) *stderrStr = @(strerror(rc));
        return -1;
    }
    posix_spawnattr_t attributes;
    rc = posix_spawnattr_init(&attributes);
    if (rc != 0) {
        posix_spawn_file_actions_destroy(&actions);
        free(argv);
        if (stderrStr) *stderrStr = @(strerror(rc));
        return -1;
    }
    rc = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    if (!rc) rc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!rc) rc = posix_spawn_file_actions_adddup2(&actions,
        outPipe ? outPipe.fileHandleForWriting.fileDescriptor : outputFD, STDOUT_FILENO);
    if (!rc) rc = posix_spawn_file_actions_adddup2(&actions, errPipe.fileHandleForWriting.fileDescriptor, STDERR_FILENO);
    NSArray<NSFileHandle *> *handles = @[errPipe.fileHandleForReading, errPipe.fileHandleForWriting];
    if (outPipe) handles = [handles arrayByAddingObjectsFromArray:
        @[outPipe.fileHandleForReading, outPipe.fileHandleForWriting]];
    for (NSFileHandle *handle in handles) {
        if (!rc) rc = posix_spawn_file_actions_addclose(&actions, handle.fileDescriptor);
    }
    pid_t pid = -1;
    if (!rc) rc = posix_spawn(&pid, argv[0], &actions, &attributes, argv, *_NSGetEnviron());
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);
    free(argv);
    [outPipe.fileHandleForWriting closeFile];
    [errPipe.fileHandleForWriting closeFile];
    if (rc != 0) {
        if (stderrStr) *stderrStr = @(strerror(rc));
        return -1;
    }
    __block NSData *errD = nil;
    dispatch_group_t readers = dispatch_group_create();
    dispatch_group_async(readers, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        errD = [errPipe.fileHandleForReading readDataToEndOfFile];
    });
    NSData *outD = [outPipe.fileHandleForReading readDataToEndOfFile];
    dispatch_group_wait(readers, DISPATCH_TIME_FOREVER);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (stdoutStr)
        *stdoutStr = [[NSString alloc] initWithData:outD encoding:NSUTF8StringEncoding];
    if (stderrStr)
        *stderrStr = [[NSString alloc] initWithData:errD encoding:NSUTF8StringEncoding];
    return waited < 0 ? -1 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static int run_tool(NSString *launchPath, NSArray<NSString *> *args,
                    NSString **stdoutStr, NSString **stderrStr) {
    return run_tool_to_fd(launchPath, args, -1, stdoutStr, stderrStr);
}

/* ---- Mount lifecycle ---- */

typedef struct {
    NSString *diskDev;   /* e.g. /dev/disk7     — returned by hdiutil */
    NSString *dataDev;   /* e.g. /dev/disk7s1  — the APFS Data volume */
    NSString *mountPt;   /* e.g. /Volumes/...Data — where it got mounted */
} MountState;

static void unmount_and_detach(MountState *st) {
    if (st->dataDev) {
        (void)run_tool(@"/usr/sbin/diskutil",
                       @[@"unmount", @"force", st->dataDev], NULL, NULL);
    }
    if (st->diskDev) {
        (void)run_tool(@"/usr/bin/hdiutil",
                       @[@"detach", @"-force", st->diskDev], NULL, NULL);
    }
    st->diskDev = nil;
    st->dataDev = nil;
    st->mountPt = nil;
}

/* Parse `hdiutil attach -plist` output to find the /dev/diskN whole-image
 * parent device (the one carrying the GPT partition table). The hdiutil
 * output lists many devices of the form /dev/diskN (parent) and /dev/diskNsM
 * (partitions), plus virtual-container devices created by APFS probing.
 * Only the GPT parent has content-hint == "GUID_partition_scheme". */
static NSString *parse_first_dev(NSString *plistXml) {
    NSData *data = [plistXml dataUsingEncoding:NSUTF8StringEncoding];
    NSError *err = nil;
    id parsed = [NSPropertyListSerialization propertyListWithData:data
                                                            options:0
                                                             format:NULL
                                                              error:&err];
    if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
    NSArray *sysEntities = parsed[@"system-entities"];
    if (![sysEntities isKindOfClass:[NSArray class]]) return nil;

    for (NSDictionary *e in sysEntities) {
        NSString *hint = e[@"content-hint"];
        NSString *dev  = e[@"dev-entry"];
        if (!dev) continue;
        if ([hint isEqualToString:@"GUID_partition_scheme"] ||
            [hint isEqualToString:@"Apple_partition_scheme"]) {
            return dev;
        }
    }
    /* Fallback: first entry (hdiutil always lists the root device first). */
    NSDictionary *first = sysEntities.firstObject;
    return first[@"dev-entry"];
}

static BOOL mount_disk(NSString *diskImagePath, MountState *out, NSString **errOut) {
    out->diskDev = nil;
    out->dataDev = nil;
    out->mountPt = nil;

    emit_status(@"Attaching disk image");
    NSString *sout = nil, *serr = nil;
    int rc = run_tool(@"/usr/bin/hdiutil",
                      @[@"attach", @"-nomount", @"-readwrite", @"-noverify",
                        @"-plist", diskImagePath],
                      &sout, &serr);
    if (rc != 0) {
        if (errOut) *errOut = [NSString stringWithFormat:@"hdiutil attach failed (%d): %@", rc, serr];
        return NO;
    }
    NSString *parent = parse_first_dev(sout);
    if (!parent) {
        if (errOut) *errOut = @"hdiutil returned no /dev/diskN";
        return NO;
    }
    out->diskDev = parent;
    emit_log([NSString stringWithFormat:@"Attached as %@", parent]);

    /* Find the APFS Data volume under this disk image. Apple Silicon
     * installs produce a GPT with three APFS containers (ISC, Main,
     * Recovery), so we can't derive the container from the parent name.
     * Walk `diskutil apfs list -plist` instead, matching containers by
     * PhysicalStores back to our parent partitions. */
    emit_status(@"Locating Data volume");
    NSString *plistOut = nil;
    rc = run_tool(@"/usr/sbin/diskutil",
                  @[@"apfs", @"list", @"-plist"], &plistOut, &serr);
    if (rc != 0 || plistOut.length == 0) {
        unmount_and_detach(out);
        if (errOut) *errOut = [NSString stringWithFormat:@"diskutil apfs list failed: %@", serr];
        return NO;
    }

    NSData *pd = [plistOut dataUsingEncoding:NSUTF8StringEncoding];
    NSError *perr = nil;
    id parsed = [NSPropertyListSerialization propertyListWithData:pd
                                                             options:0
                                                              format:NULL
                                                               error:&perr];
    if (![parsed isKindOfClass:[NSDictionary class]]) {
        unmount_and_detach(out);
        if (errOut) *errOut = @"diskutil plist parse failed";
        return NO;
    }

    NSString *parentName = [parent lastPathComponent];   /* e.g. "disk4" */
    NSString *prefix = [parentName stringByAppendingString:@"s"]; /* "disk4s" */

    NSString *dataVol = nil;
    for (NSDictionary *container in parsed[@"Containers"]) {
        BOOL ours = NO;
        for (NSDictionary *store in container[@"PhysicalStores"]) {
            NSString *dev = store[@"DeviceIdentifier"];
            if ([dev hasPrefix:prefix]) { ours = YES; break; }
        }
        if (!ours) continue;

        for (NSDictionary *volume in container[@"Volumes"]) {
            NSArray *roles = volume[@"Roles"];
            if ([roles isKindOfClass:[NSArray class]] &&
                [roles containsObject:@"Data"]) {
                dataVol = volume[@"DeviceIdentifier"];
                break;
            }
        }
        if (dataVol) break;
    }

    if (!dataVol) {
        unmount_and_detach(out);
        if (errOut) *errOut = @"No APFS Data-role volume found in image";
        return NO;
    }
    out->dataDev = [NSString stringWithFormat:@"/dev/%@", dataVol];
    emit_log([NSString stringWithFormat:@"Data volume: %@", out->dataDev]);

    emit_status(@"Mounting Data volume");
    NSString *mountOut = nil;
    rc = run_tool(@"/usr/sbin/diskutil",
                  @[@"mount", out->dataDev], &mountOut, &serr);
    if (rc != 0) {
        unmount_and_detach(out);
        if (errOut) *errOut = [NSString stringWithFormat:@"diskutil mount failed: %@", serr];
        return NO;
    }

    /* diskutil prints "Volume <name> on <dev> mounted" — query info for the path. */
    NSString *infoOut = nil;
    rc = run_tool(@"/usr/sbin/diskutil",
                  @[@"info", out->dataDev], &infoOut, &serr);
    if (rc != 0) {
        unmount_and_detach(out);
        if (errOut) *errOut = @"diskutil info failed";
        return NO;
    }
    NSString *mp = nil;
    for (NSString *line in [infoOut componentsSeparatedByString:@"\n"]) {
        NSRange r = [line rangeOfString:@"Mount Point:"];
        if (r.location == NSNotFound) continue;
        NSString *rest = [[line substringFromIndex:r.location + r.length]
                             stringByTrimmingCharactersInSet:
                                 [NSCharacterSet whitespaceCharacterSet]];
        if (rest.length) mp = rest;
        break;
    }
    if (!mp) {
        unmount_and_detach(out);
        if (errOut) *errOut = @"Data volume mount point not found";
        return NO;
    }
    out->mountPt = mp;
    emit_log([NSString stringWithFormat:@"Mounted at %@", mp]);

    /* APFS volumes from a disk image are mounted with ignore-ownership
     * by default — chown(path, 0, 0) will silently no-op. Enable
     * ownership so our root:wheel chown actually persists to disk. */
    rc = run_tool(@"/usr/sbin/diskutil",
                  @[@"enableOwnership", mp], NULL, &serr);
    if (rc != 0) {
        emit_log([NSString stringWithFormat:@"enableOwnership failed (non-fatal): %@", serr]);
    }
    return YES;
}

/* ---- Manifest ---- */

typedef struct {
    /* Non-retaining: these point into autoreleased NSArrays from
     * load_manifest that outlive the whole stage command (the only
     * @autoreleasepool wraps cmd_stage in main). NSValue stores raw bytes and
     * never retains them, so the struct members must not be __strong. */
    __unsafe_unretained NSString *src;
    __unsafe_unretained NSString *destRel;
    mode_t    mode;
    uid_t     uid;
    gid_t     gid;
} StageEntry;

static BOOL parse_owner(NSString *ownerStr, uid_t *uid, gid_t *gid, NSString **errOut) {
    NSArray *parts = [ownerStr componentsSeparatedByString:@":"];
    if (parts.count != 2) {
        if (errOut) *errOut = [NSString stringWithFormat:@"invalid owner '%@'", ownerStr];
        return NO;
    }
    const char *user = [parts[0] UTF8String];
    const char *grp  = [parts[1] UTF8String];
    struct passwd *pw = getpwnam(user);
    struct group  *gr = getgrnam(grp);
    if (!pw || !gr) {
        if (errOut) *errOut = [NSString stringWithFormat:@"unknown user/group '%@'", ownerStr];
        return NO;
    }
    *uid = pw->pw_uid;
    *gid = gr->gr_gid;
    return YES;
}

static NSArray<NSValue *> *load_manifest(NSString *path, NSString **errOut) {
    NSError *rErr = nil;
    NSString *text = [NSString stringWithContentsOfFile:path
                                               encoding:NSUTF8StringEncoding
                                                  error:&rErr];
    if (!text) {
        if (errOut) *errOut = rErr.localizedDescription;
        return nil;
    }
    /* Strip BOM if present. */
    if ([text hasPrefix:@"\uFEFF"]) text = [text substringFromIndex:1];

    NSMutableArray *rows = [NSMutableArray array];
    NSArray *lines = [text componentsSeparatedByString:@"\n"];
    int lineno = 0;
    for (NSString *raw in lines) {
        lineno++;
        NSString *line = [raw stringByTrimmingCharactersInSet:
                             [NSCharacterSet whitespaceCharacterSet]];
        if (line.length == 0 || [line hasPrefix:@"#"]) continue;

        NSArray *fields = [line componentsSeparatedByString:@"\t"];
        if (fields.count != 4) {
            if (errOut) *errOut = [NSString stringWithFormat:
                @"manifest line %d: need 4 tab-separated fields", lineno];
            return nil;
        }
        StageEntry e = {0};
        e.src     = fields[0];
        e.destRel = fields[1];
        e.mode    = (mode_t)strtol([fields[2] UTF8String], NULL, 8);
        NSString *perr = nil;
        if (!parse_owner(fields[3], &e.uid, &e.gid, &perr)) {
            if (errOut) *errOut = [NSString stringWithFormat:
                @"manifest line %d: %@", lineno, perr];
            return nil;
        }
        [rows addObject:[NSValue valueWithBytes:&e objCType:@encode(StageEntry)]];
    }
    return rows;
}

/* ---- Staging ---- */

static BOOL mkdirs_root(NSString *dir, NSString **errOut) {
    NSFileManager *fm = [NSFileManager defaultManager];
    if ([fm fileExistsAtPath:dir]) return YES;
    NSError *err = nil;
    /* createDirectoryAtPath inherits creator uid/gid; we'll chown afterwards if needed. */
    if (![fm createDirectoryAtPath:dir
        withIntermediateDirectories:YES
                         attributes:@{NSFilePosixPermissions: @(0755)}
                              error:&err]) {
        if (errOut) *errOut = err.localizedDescription;
        return NO;
    }
    return YES;
}

static BOOL stage_entry(StageEntry e, NSString *mountPt, NSString **errOut) {
    NSString *dst = [mountPt stringByAppendingPathComponent:e.destRel];
    NSString *dstDir = [dst stringByDeletingLastPathComponent];

    if (!mkdirs_root(dstDir, errOut)) return NO;

    NSFileManager *fm = [NSFileManager defaultManager];
    [fm removeItemAtPath:dst error:nil];
    NSError *cpErr = nil;
    if (![fm copyItemAtPath:e.src toPath:dst error:&cpErr]) {
        if (errOut) *errOut = [NSString stringWithFormat:@"copy %@ -> %@: %@",
                               e.src, e.destRel, cpErr.localizedDescription];
        return NO;
    }
    if (removexattr(dst.fileSystemRepresentation, "com.apple.quarantine", 0) != 0 &&
        errno != ENOATTR) {
        if (errOut) *errOut = [NSString stringWithFormat:@"remove quarantine %@: %s",
                               e.destRel, strerror(errno)];
        return NO;
    }
    if (chown(dst.fileSystemRepresentation, e.uid, e.gid) != 0) {
        if (errOut) *errOut = [NSString stringWithFormat:@"chown %@: %s",
                               e.destRel, strerror(errno)];
        return NO;
    }
    if (chmod(dst.fileSystemRepresentation, e.mode) != 0) {
        if (errOut) *errOut = [NSString stringWithFormat:@"chmod %@: %s",
                               e.destRel, strerror(errno)];
        return NO;
    }
    return YES;
}

static BOOL write_plist(NSDictionary *plist, NSString *path,
                         uid_t uid, gid_t gid, mode_t mode,
                         NSString **errOut) {
    NSError *e = nil;
    NSData *d = [NSPropertyListSerialization dataWithPropertyList:plist
                                                            format:NSPropertyListXMLFormat_v1_0
                                                           options:0
                                                             error:&e];
    if (!d) {
        if (errOut) *errOut = [NSString stringWithFormat:@"plist serialize: %@",
                               e.localizedDescription];
        return NO;
    }
    [[NSFileManager defaultManager] createDirectoryAtPath:
        [path stringByDeletingLastPathComponent]
                                withIntermediateDirectories:YES
                                                 attributes:nil error:nil];
    if (![d writeToFile:path atomically:YES]) {
        if (errOut) *errOut = [NSString stringWithFormat:@"write %@", path];
        return NO;
    }
    chown(path.fileSystemRepresentation, uid, gid);
    chmod(path.fileSystemRepresentation, mode);
    return YES;
}

/* Enable the built-in OpenSSH daemon by clearing its Disabled flag in
 * launchd's override database. This works offline (disk mounted on the
 * host) and survives reboots, which `systemsetup -setremotelogin on`
 * does not from a LaunchDaemon context on modern macOS (requires Full
 * Disk Access through TCC that root LaunchDaemons don't have). */
static BOOL enable_ssh(NSString *mountPt, NSString **errOut) {
    emit_status(@"Enabling SSH (launchd override)");

    NSString *path = [mountPt stringByAppendingPathComponent:
        @"private/var/db/com.apple.xpc.launchd/disabled.plist"];
    NSMutableDictionary *d =
        [[NSDictionary dictionaryWithContentsOfFile:path] mutableCopy];
    if (!d) {
        /* Alternate layout without the /private firmlink indirection. */
        NSString *alt = [mountPt stringByAppendingPathComponent:
            @"var/db/com.apple.xpc.launchd/disabled.plist"];
        d = [[NSDictionary dictionaryWithContentsOfFile:alt] mutableCopy];
        if (d) path = alt;
    }
    if (!d) d = [NSMutableDictionary dictionary];

    d[@"com.openssh.sshd"] = @NO;   /* NO = not disabled */
    return write_plist(d, path, 0, 0, 0644, errOut);
}

/* Drop a sidecar file with the user's chosen display name so firstboot.sh
 * can apply it via `scutil --set` on first boot. Writing the SystemConfig
 * preferences.plist offline does not work: configd owns that file and
 * regenerates it at boot from its own state, falling back to the hardware
 * model name ("Apple Virtual Machine") if it never saw a live API call.
 * The canonical path is SCDynamicStoreSetComputerName /
 * SCPreferencesSetLocalHostName, which scutil wraps. */
static BOOL set_computer_name(NSString *mountPt, NSString *displayName,
                              NSString **errOut) {
    emit_status([NSString stringWithFormat:@"Queueing computer name (%@)",
                                            displayName]);

    NSString *dir = [mountPt stringByAppendingPathComponent:
        @"Library/AppSandbox"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                              withIntermediateDirectories:YES
                                               attributes:nil error:nil];

    NSString *path = [dir stringByAppendingPathComponent:@"computer-name"];
    NSError *err = nil;
    if (![displayName writeToFile:path atomically:YES
                         encoding:NSUTF8StringEncoding error:&err]) {
        if (errOut) *errOut = err.localizedDescription;
        return NO;
    }
    chown(path.fileSystemRepresentation, 0, 0);
    chmod(path.fileSystemRepresentation, 0644);
    return YES;
}

static MountState g_mount = {0};
static NSString *g_worker_tmp;

static BOOL grow_disk_image(NSString *path, uint64_t bytes, BOOL macGuest, BOOL editing) {
    const char *source = path.fileSystemRepresentation;
    struct stat original;
    if (lstat(source, &original) != 0 || !S_ISREG(original.st_mode) || original.st_size <= 0) {
        emit_error(@"Cannot read the virtual disk image");
        return NO;
    }
    if (bytes <= (uint64_t)original.st_size) {
        if (!editing || bytes == (uint64_t)original.st_size) return YES;
        emit_error(@"The virtual disk cannot be shrunk");
        return NO;
    }

    emit_status(@"Expanding disk image");
    char temp[PATH_MAX];
    int len = snprintf(temp, sizeof temp, "%s/.disk-grow-XXXXXX",
                       path.stringByDeletingLastPathComponent.fileSystemRepresentation);
    if (len < 0 || (size_t)len >= sizeof temp || !mkdtemp(temp)) {
        emit_error(@"Cannot create a temporary directory beside the virtual disk");
        return NO;
    }

    g_worker_tmp = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:temp length:strlen(temp)];
    NSString *target = [g_worker_tmp stringByAppendingPathComponent:@"disk.img"];
    if (copyfile(source, target.fileSystemRepresentation, NULL, COPYFILE_ALL | COPYFILE_CLONE | COPYFILE_EXCL) != 0) {
        emit_error([NSString stringWithFormat:@"Cannot copy the virtual disk: %s", strerror(errno)]);
        return NO;
    }

    blockio_t *io = blockio_open(target.fileSystemRepresentation);
    BOOL ok = io && blockio_size(io) == (uint64_t)original.st_size &&
        gpt_grow_disk(io, bytes, macGuest) == 0;
    if (blockio_close(io) != 0) ok = NO;
    if (!ok) {
        emit_error(@"Cannot prepare the enlarged partition map");
        return NO;
    }
    check_cancelled();
    struct stat current;
    if (lstat(source, &current) != 0 || current.st_dev != original.st_dev ||
        current.st_ino != original.st_ino || current.st_size != original.st_size ||
        current.st_mtimespec.tv_sec != original.st_mtimespec.tv_sec ||
        current.st_mtimespec.tv_nsec != original.st_mtimespec.tv_nsec) {
        emit_error(@"The virtual disk changed during the resize");
        return NO;
    }
    if (rename(target.fileSystemRepresentation, source) != 0) {
        emit_error([NSString stringWithFormat:@"Cannot replace the virtual disk: %s", strerror(errno)]);
        return NO;
    }
    return YES;
}

/* ---- "stage" subcommand ---- */

static int cmd_stage(int argc, char **argv) {
    NSString *diskPath = nil;
    NSString *manifest = nil;
    NSString *computerName = nil;
    NSString *waitForUser = nil;
    NSString *keyboardSource = nil;
    uint64_t diskBytes = 0;
    BOOL sshOn = NO;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc)
            diskPath = [NSString stringWithUTF8String:argv[++i]];
        else if (strcmp(argv[i], "--disk-gb") == 0 && i + 1 < argc)
            diskBytes = strtoull(argv[++i], NULL, 10) * 1024 * 1024 * 1024;
        else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc)
            manifest = [NSString stringWithUTF8String:argv[++i]];
        else if (strcmp(argv[i], "--computer-name") == 0 && i + 1 < argc)
            computerName = [NSString stringWithUTF8String:argv[++i]];
        else if (strcmp(argv[i], "--wait-for-user") == 0 && i + 1 < argc)
            waitForUser = [NSString stringWithUTF8String:argv[++i]];
        else if (strcmp(argv[i], "--keyboard-source") == 0 && i + 1 < argc)
            keyboardSource = [NSString stringWithUTF8String:argv[++i]];
        else if (strcmp(argv[i], "--enable-ssh") == 0)
            sshOn = YES;
    }
    if (!diskPath || !manifest) {
        emit_error(@"stage: --disk and --manifest required");
        return 2;
    }
    if (geteuid() != 0) {
        emit_error(@"stage: must run through the elevated AppSandbox core");
        return 2;
    }

    NSString *err = nil;
    NSArray *entries = load_manifest(manifest, &err);
    if (!entries) { emit_error(err); return 3; }

    emit_progress(5, @"Loaded manifest");

    if (!grow_disk_image(diskPath, diskBytes, YES, NO)) return 4;

    if (!mount_disk(diskPath, &g_mount, &err)) {
        emit_error(err);
        return 4;
    }

    emit_progress(30, @"Staging files");
    int total = (int)entries.count;
    int fi = 0;
    for (NSValue *v in entries) {
        StageEntry e = {0};
        [v getValue:&e];
        fi++;
        emit_progress(30 + (40 * fi / MAX(total, 1)),
                      [NSString stringWithFormat:@"Copying %@", e.destRel]);
        if (!stage_entry(e, g_mount.mountPt, &err)) {
            unmount_and_detach(&g_mount);
            emit_error(err);
            return 5;
        }
    }

    if (waitForUser.length) {
        NSString *base = [g_mount.mountPt stringByAppendingPathComponent:@"Library/AppSandbox"];
        NSMutableDictionary *settings = [@{@"firstboot-user": waitForUser,
                                            @"enable-ssh": sshOn ? @"1" : @"0"} mutableCopy];
        if (keyboardSource.length)
            settings[@"keyboard-source"] = [NSString stringWithFormat:@"%@\n%@", waitForUser, keyboardSource];
        for (NSString *name in settings) {
            NSString *path = [base stringByAppendingPathComponent:name];
            if (![settings[name] writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil]) {
                unmount_and_detach(&g_mount);
                emit_error(@"stage: cannot write first-boot settings");
                return 6;
            }
            chown(path.fileSystemRepresentation, 0, 0);
            chmod(path.fileSystemRepresentation, 0644);
        }
    }

    /* Enable SSH only if the user opted in at create time. When enabled,
     * we flip launchd's disabled.plist offline so sshd is on from first
     * boot, and the host-side vsock SSH proxy exposes it on a loopback
     * port. When disabled, sshd stays off. */
    if (sshOn) {
        emit_progress(93, @"Enabling SSH");
        if (!enable_ssh(g_mount.mountPt, &err)) {
            unmount_and_detach(&g_mount);
            emit_error(err);
            return 9;
        }
    }

    if (computerName.length) {
        emit_progress(94, @"Setting computer name");
        if (!set_computer_name(g_mount.mountPt, computerName, &err)) {
            unmount_and_detach(&g_mount);
            emit_error(err);
            return 10;
        }
    }

    emit_progress(95, @"Unmounting");
    unmount_and_detach(&g_mount);

    emit_progress(100, @"Done");
    emit_done(diskPath);
    return 0;
}

void image_check_cancelled(void) {
    if (getppid() == 1) cancel_on_signal(SIGTERM);
    check_cancelled();
}

@interface ImageDownloadDelegate : NSObject <NSURLSessionDataDelegate>
@property (nonatomic, assign) ImageTransfer *transfer;
@property (nonatomic, assign) int result;
@property (nonatomic, strong) dispatch_semaphore_t done;
@end

@implementation ImageDownloadDelegate
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
 willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest *))completionHandler {
    completionHandler(!self.transfer->expected && [request.URL.scheme isEqualToString:@"https"] ? request : nil);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
 didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
    int status = (int)http.statusCode;
    self.result = image_response(self.transfer, status, http.expectedContentLength,
                                 [http valueForHTTPHeaderField:@"Content-Range"].UTF8String);
    completionHandler(self.result ? NSURLSessionResponseCancel : NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
    if (image_write(self.transfer, data.bytes, data.length)) [task cancel];
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    if (error && !self.result) self.result = 1;
    dispatch_semaphore_signal(self.done);
}
@end

int image_request(const char *url, ImageTransfer *transfer) {
    ImageDownloadDelegate *delegate = [ImageDownloadDelegate new];
    delegate.transfer = transfer;
    delegate.done = dispatch_semaphore_create(0);
    NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    cfg.timeoutIntervalForRequest = 60;
    cfg.waitsForConnectivity = NO;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@(url)]];
    [request setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
    if (transfer->offset)
        [request setValue:[NSString stringWithFormat:@"bytes=%lld-", transfer->offset] forHTTPHeaderField:@"Range"];
    NSURLSessionDataTask *task = [session dataTaskWithRequest:request];
    [task resume];
    while (dispatch_semaphore_wait(delegate.done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC))) {
        if (__atomic_load_n(&g_cancelled, __ATOMIC_RELAXED)) [task cancel];
    }
    [session finishTasksAndInvalidate];
    check_cancelled();
    return delegate.result;
}

/* ---- Install progress observer ---- */

@interface InstallProgressObserver : NSObject
@property (nonatomic, strong) NSProgress *observed;
@property (nonatomic, assign) int lastPct;
@end
@implementation InstallProgressObserver
- (instancetype)init { self = [super init]; if (self) _lastPct = -1; return self; }
- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary *)change
                       context:(void *)context {
    (void)object; (void)change; (void)context;
    if (![keyPath isEqualToString:@"fractionCompleted"]) return;
    int pct = (int)(self.observed.fractionCompleted * 100.0);
    if (pct == self.lastPct) return;
    self.lastPct = pct;
    emit_progress(pct, [NSString stringWithFormat:@"Installing macOS (%d%%)", pct]);
}
@end

/* ---- "fetch-ipsw" subcommand ---- */

static int cmd_fetch_ipsw(int argc, char **argv) {
    NSString *outPath = nil;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--output") == 0 && i + 1 < argc)
            outPath = [NSString stringWithUTF8String:argv[++i]];
    }
    if (!outPath) { emit_error(@"fetch-ipsw: --output required"); return 2; }

    __block VZMacOSRestoreImage *image = nil;
    emit_status(@"Checking image");
    [VZMacOSRestoreImage fetchLatestSupportedWithCompletionHandler:^(VZMacOSRestoreImage *img, NSError *err) {
        image = img;
        if (!img) emit_error(err.localizedDescription ?: @"No supported restore image");
        CFRunLoopStop(CFRunLoopGetMain());
    }];
    CFRunLoopRun();
    if (!image) return 3;
    NSData *url = [image.URL.absoluteString dataUsingEncoding:NSUTF8StringEncoding];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(url.bytes, (CC_LONG)url.length, digest);
    NSMutableString *identity = [NSMutableString string];
    for (size_t i = 0; i < sizeof digest; i++) [identity appendFormat:@"%02x", digest[i]];
    int result = image_download(outPath.fileSystemRepresentation, identity.UTF8String, 0,
                                image.URL.absoluteString.UTF8String, 0);
    if (result) {
        image_download_error(result, "macOS");
        return 4;
    }
    emit_done(outPath);
    return 0;
}

/* ---- "install" subcommand ---- */

/* Hold installer + observer across the async call so ARC doesn't release them. */
static VZMacOSInstaller        *g_installer = nil;
static InstallProgressObserver *g_progressObs = nil;
static VZVirtualMachine        *g_installVM = nil;

static int cmd_install(int argc, char **argv) {
    NSString *name = nil, *vmDir = nil, *ipsw = nil, *diskPath = nil;
    NSString *macAddress = nil;
    int ramMb = 0, cpus = 0, diskGb = 0;
    int networkFd = -1;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) name = @(argv[++i]);
        else if (strcmp(argv[i], "--vm-dir") == 0 && i + 1 < argc) vmDir = @(argv[++i]);
        else if (strcmp(argv[i], "--disk-path") == 0 && i + 1 < argc) diskPath = @(argv[++i]);
        else if (strcmp(argv[i], "--ipsw") == 0 && i + 1 < argc) ipsw = @(argv[++i]);
        else if (strcmp(argv[i], "--ram-mb") == 0 && i + 1 < argc) ramMb = atoi(argv[++i]);
        else if (strcmp(argv[i], "--cpus") == 0 && i + 1 < argc) cpus = atoi(argv[++i]);
        else if (strcmp(argv[i], "--disk-gb") == 0 && i + 1 < argc) diskGb = atoi(argv[++i]);
        else if (strcmp(argv[i], "--mac-address") == 0 && i + 1 < argc) macAddress = @(argv[++i]);
        else if (strcmp(argv[i], "--network-fd") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "0") == 0) networkFd = STDIN_FILENO;
        }
    }
    if (!name || !vmDir || !ipsw || ramMb <= 0 || cpus <= 0 || diskGb <= 0 || networkFd < 0) {
        emit_error(@"install: --name --vm-dir --ipsw --ram-mb --cpus --disk-gb --network-fd all required");
        return 2;
    }
    int socketType = 0;
    socklen_t typeLength = sizeof(socketType), peerLength = sizeof(struct sockaddr_storage);
    struct sockaddr_storage peer;
    if (getsockopt(networkFd, SOL_SOCKET, SO_TYPE, &socketType, &typeLength) != 0 ||
        socketType != SOCK_DGRAM ||
        getpeername(networkFd, (struct sockaddr *)&peer, &peerLength) != 0 || peer.ss_family != AF_UNIX) {
        emit_error(@"install: a connected core-owned datagram network socket is required");
        return 2;
    }
    NSFileHandle *networkHandle = [[NSFileHandle alloc] initWithFileDescriptor:networkFd closeOnDealloc:NO];
    VZMACAddress *mac = macAddress ? [[VZMACAddress alloc] initWithString:macAddress] : nil;
    if (macAddress && !mac.isUnicastAddress) {
        emit_error(@"install: invalid MAC address");
        return 2;
    }

    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *mkErr = nil;
    if (![fm createDirectoryAtPath:vmDir withIntermediateDirectories:YES
                        attributes:nil error:&mkErr]) {
        emit_error([NSString stringWithFormat:@"mkdir %@: %@", vmDir, mkErr.localizedDescription]);
        return 3;
    }

    if (!diskPath) diskPath = [vmDir stringByAppendingPathComponent:@"disk.img"];
    NSString *auxPath  = [vmDir stringByAppendingPathComponent:@"aux.img"];
    NSString *hwPath   = [vmDir stringByAppendingPathComponent:@"hardware.bin"];
    NSString *midPath  = [vmDir stringByAppendingPathComponent:@"machine-id.bin"];

    emit_status(@"Creating disk image");
    uint64_t sizeBytes = (uint64_t)diskGb * 1024ULL * 1024ULL * 1024ULL;
    int dfd = open(diskPath.fileSystemRepresentation,
                   O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (dfd < 0) {
        emit_error([NSString stringWithFormat:@"open disk.img: %s", strerror(errno)]);
        return 4;
    }
    if (ftruncate(dfd, (off_t)sizeBytes) != 0) {
        int e = errno; close(dfd);
        emit_error([NSString stringWithFormat:@"ftruncate disk.img: %s", strerror(e)]);
        return 4;
    }
    close(dfd);
    emit_progress(5, @"Disk image created");

    __block int exitCode = 0;

    dispatch_async(dispatch_get_main_queue(), ^{
        emit_status(@"Loading restore image");
        [VZMacOSRestoreImage loadFileURL:[NSURL fileURLWithPath:ipsw]
                        completionHandler:^(VZMacOSRestoreImage * _Nullable img,
                                            NSError * _Nullable loadErr) {
            /* loadFileURL's completion fires on an internal queue. All
             * subsequent VZ APIs (VZVirtualMachine, VZMacOSInstaller,
             * VZMacAuxiliaryStorage) require the main queue. */
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!img) {
                    emit_error(loadErr.localizedDescription ?: @"failed to load IPSW");
                    exitCode = 5;
                    CFRunLoopStop(CFRunLoopGetMain());
                    return;
                }

                VZMacOSConfigurationRequirements *reqs = img.mostFeaturefulSupportedConfiguration;
                if (!reqs) {
                    emit_error(@"restore image has no supported configuration on this host");
                    exitCode = 6;
                    CFRunLoopStop(CFRunLoopGetMain());
                    return;
                }

                int finalCpus = MAX(cpus, (int)reqs.minimumSupportedCPUCount);
                uint64_t ramBytes = (uint64_t)ramMb * 1024ULL * 1024ULL;
                if (ramBytes < reqs.minimumSupportedMemorySize) {
                    emit_error([NSString stringWithFormat:@"This macOS restore image requires at least %llu MB of RAM.",
                        (reqs.minimumSupportedMemorySize + (1ULL << 20) - 1) >> 20]);
                    exitCode = 6;
                    CFRunLoopStop(CFRunLoopGetMain());
                    return;
                }

                VZMacHardwareModel *hw = reqs.hardwareModel;
                [hw.dataRepresentation writeToFile:hwPath atomically:YES];

                VZMacMachineIdentifier *mid = [[VZMacMachineIdentifier alloc] init];
                [mid.dataRepresentation writeToFile:midPath atomically:YES];

                NSError *auxErr = nil;
                VZMacAuxiliaryStorage *aux = [[VZMacAuxiliaryStorage alloc]
                    initCreatingStorageAtURL:[NSURL fileURLWithPath:auxPath]
                               hardwareModel:hw
                                     options:VZMacAuxiliaryStorageInitializationOptionAllowOverwrite
                                       error:&auxErr];
                if (!aux) {
                    emit_error(auxErr.localizedDescription ?: @"aux storage creation failed");
                    exitCode = 7;
                    CFRunLoopStop(CFRunLoopGetMain());
                    return;
                }

                NSError *attErr = nil;
                VZDiskImageStorageDeviceAttachment *att =
                    [[VZDiskImageStorageDeviceAttachment alloc]
                        initWithURL:[NSURL fileURLWithPath:diskPath]
                            readOnly:NO error:&attErr];
                if (!att) {
                    emit_error(attErr.localizedDescription ?: @"disk attach failed");
                    exitCode = 8;
                    CFRunLoopStop(CFRunLoopGetMain());
                    return;
                }

                VZVirtualMachineConfiguration *config = [[VZVirtualMachineConfiguration alloc] init];
                config.CPUCount   = (NSUInteger)finalCpus;
                config.memorySize = ramBytes;

                VZMacPlatformConfiguration *platform = [[VZMacPlatformConfiguration alloc] init];
                platform.hardwareModel      = hw;
                platform.machineIdentifier  = mid;
                platform.auxiliaryStorage   = aux;
                config.platform   = platform;
                config.bootLoader = [[VZMacOSBootLoader alloc] init];
                config.storageDevices = @[[[VZVirtioBlockDeviceConfiguration alloc]
                                              initWithAttachment:att]];

                VZMacGraphicsDeviceConfiguration *gfx = [[VZMacGraphicsDeviceConfiguration alloc] init];
                gfx.displays = @[[[VZMacGraphicsDisplayConfiguration alloc]
                                      initWithWidthInPixels:2560
                                             heightInPixels:1600
                                              pixelsPerInch:144]];
                config.graphicsDevices = @[gfx];

                config.keyboards        = @[[[VZUSBKeyboardConfiguration alloc] init]];
                config.pointingDevices  = @[[[VZMacTrackpadConfiguration alloc] init],
                                            [[VZUSBScreenCoordinatePointingDeviceConfiguration alloc] init]];

                VZVirtioNetworkDeviceConfiguration *netCfg = [[VZVirtioNetworkDeviceConfiguration alloc] init];
                if (mac) netCfg.MACAddress = mac;
                netCfg.attachment = [[VZFileHandleNetworkDeviceAttachment alloc] initWithFileHandle:networkHandle];
                config.networkDevices = @[netCfg];

                config.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];

                NSError *valErr = nil;
                if (![config validateWithError:&valErr]) {
                    emit_error(valErr.localizedDescription ?: @"invalid VM config");
                    exitCode = 9;
                    CFRunLoopStop(CFRunLoopGetMain());
                    return;
                }

                g_installVM = [[VZVirtualMachine alloc] initWithConfiguration:config];
                g_installer = [[VZMacOSInstaller alloc]
                                   initWithVirtualMachine:g_installVM
                                           restoreImageURL:[NSURL fileURLWithPath:ipsw]];

                g_progressObs = [[InstallProgressObserver alloc] init];
                g_progressObs.observed = g_installer.progress;
                [g_installer.progress addObserver:g_progressObs
                                       forKeyPath:@"fractionCompleted"
                                          options:NSKeyValueObservingOptionNew
                                          context:NULL];

                emit_status(@"Installing macOS");
                [g_installer installWithCompletionHandler:^(NSError * _Nullable installErr) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        @try {
                            [g_installer.progress removeObserver:g_progressObs
                                                      forKeyPath:@"fractionCompleted"];
                        } @catch (__unused NSException *ex) {}
                        if (installErr) {
                            emit_error(installErr.localizedDescription);
                            exitCode = 10;
                        } else {
                            emit_progress(100, @"Install complete");
                            emit_done(diskPath);
                        }
                        CFRunLoopStop(CFRunLoopGetMain());
                    });
                }];
            });
        }];
    });

    CFRunLoopRun();
    g_installer = nil;
    g_progressObs = nil;
    g_installVM = nil;
    return exitCode;
}

/* ======================================================================== *
 *  "build-windows" subcommand
 *
 *  From-scratch Windows 11 ARM64 VM disk creation on macOS. Mirrors the Windows
 *  VHDX-first deploy path (generate_unattend_vhdx + generate_vhdx_setup_cmd +
 *  generate_vhdx_setupcomplete + generate_vhdx_manifest) but writes our OWN NTFS
 *  via win_disk_build() instead of DISM:
 *    1. mount the Microsoft ISO read-only -> sources/install.wim
 *    2. generate unattend.xml + setup.cmd + SetupComplete.cmd into a temp dir
 *    3. build a "<host-src>\t<guest-dest>" manifest: answer file at
 *       \Windows\Panther, agent EXEs + test-signed drivers + devcon at
 *       \Windows\AppSandbox[\drivers], SetupComplete.cmd at \Windows\Setup\Scripts
 *    4. win_disk_build() applies the WIM image then stages our files at those
 *       real guest paths (mkdir -p over the apply-built dir map)
 *    5. unmount the ISO + remove the temp dir
 *
 *  The SetupComplete.cmd differs from the Windows one in one way: it also installs
 *  the AppSandboxSHM PCI driver (pnputil), since the Mac transport is ivshmem rather
 *  than AF_HYPERV. testMode (Secure Boot off + test signing on) is mandatory: the
 *  guest drivers are test-signed. ======================================================================== */

/* Append "<src>\t<dest>\n" to the manifest if src exists on the host. */
static int bw_manifest_add(FILE *mf, NSString *src, const char *dest) {
    if (!src || ![[NSFileManager defaultManager] fileExistsAtPath:src]) return 0;
    fprintf(mf, "%s\t%s\n", src.UTF8String, dest);
    return 1;
}

int prefetch_sha256_file(const char *path, char *hex) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) { close(fd); return -1; }
    uint8_t *buf = malloc(1 << 20);
    if (!buf) { close(fd); return -1; }
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    ssize_t n;
    off_t total = 0;
    while ((n = read(fd, buf, 1 << 20)) != 0) {
        check_cancelled();
        if (n < 0) { if (errno == EINTR) continue; break; }
        CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
        total += n;
    }
    free(buf);
    close(fd);
    if (n || total != st.st_size) return -1;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    for (size_t i = 0; i < sizeof digest; i++) snprintf(hex + 2*i, 3, "%02x", digest[i]);
    return 0;
}

static NSString *bw_sha256_file(NSString *path) {
    char hex[65];
    return prefetch_sha256_file(path.fileSystemRepresentation, hex) ? nil : @(hex);
}

static int bw_windows_files(WindowsCatalog *catalog, const char *url, const char *hash, int size, void *context) {
    NSArray *options = (__bridge NSArray *)context;
    NSData *expected = [[NSData alloc] initWithBase64EncodedString:@(hash) options:0];
    if (expected.length != CC_SHA256_DIGEST_LENGTH) return -1;
    NSString *path = [g_worker_tmp stringByAppendingPathComponent:@"products.cab"];
    if (run_tool(@"/usr/bin/curl", [options arrayByAddingObjectsFromArray:@[@(size).stringValue, @"-o", path, @(url)]], NULL, NULL)) return -1;
    NSData *data = [NSData dataWithContentsOfFile:path];
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    if (data.length != size || !CC_SHA256(data.bytes, (CC_LONG)size, digest) ||
        memcmp(expected.bytes, digest, sizeof digest)) return -1;
    NSString *xml = nil;
    if (run_tool(@"/usr/bin/tar", @[@"-xOf", path, @"products.xml"], &xml, NULL) || !xml.length) return -1;
    NSXMLDocument *doc = [[NSXMLDocument alloc] initWithXMLString:xml options:NSXMLNodeLoadExternalEntitiesNever error:nil];
    if (!doc) return -1;
    for (NSXMLElement *file in [doc nodesForXPath:@"/MCT/Catalogs/Catalog/PublishedMedia/Files/File" error:nil]) {
        if (windows_catalog_add(catalog, [file elementsForName:@"Edition"].firstObject.stringValue.UTF8String,
                                [file elementsForName:@"Architecture"].firstObject.stringValue.UTF8String,
                                [file elementsForName:@"LanguageCode"].firstObject.stringValue.UTF8String,
                                [file elementsForName:@"FileName"].firstObject.stringValue.UTF8String,
                                [file elementsForName:@"FilePath"].firstObject.stringValue.UTF8String,
                                [file elementsForName:@"Sha256"].firstObject.stringValue.UTF8String,
                                [file elementsForName:@"Size"].firstObject.stringValue.UTF8String)) return -1;
    }
    return 0;
}

static void bw_windows_catalog(NSArray<NSString *> *languages, WindowsMedia *media) {
    NSString *cert = [g_worker_tmp stringByAppendingPathComponent:@"update.crt"];
    NSArray *options = @[@"-q", @"-fsS", @"--globoff", @"--max-time", @"30", @"--max-filesize"];
    if (run_tool(@"/usr/bin/curl", [options arrayByAddingObjectsFromArray:@[@"16384", @"-o", cert,
        @WINDOWS_ROOT_URL]], NULL, NULL) ||
        ![bw_sha256_file(cert) isEqualToString:@WINDOWS_ROOT_HASH]) return;
    NSData *der = [NSData dataWithContentsOfFile:cert];
    NSString *pem = [NSString stringWithFormat:@"-----BEGIN CERTIFICATE-----\n%@\n-----END CERTIFICATE-----\n",
        [der base64EncodedStringWithOptions:NSDataBase64Encoding64CharacterLineLength]];
    if (![pem writeToFile:cert atomically:YES encoding:NSASCIIStringEncoding error:nil]) return;
    NSString *body = @WINDOWS_UPDATE_BODY;
    NSString *response = nil;
    if (run_tool(@"/usr/bin/curl", [options arrayByAddingObjectsFromArray:@[@"4194304", @"--cacert", cert,
        @"-H", @"Content-Type: application/json", @"-H", @"Accept: application/json", @"--data", body,
        @WINDOWS_UPDATE_URL]],
        &response, NULL) || !response.length) return;
    WindowsCatalog catalog = {0};
    if (!windows_catalog_read(&catalog, response.UTF8String, (__bridge void *)options, bw_windows_files)) {
        const WindowsMedia *selected = NULL;
        for (NSString *language in languages) {
            selected = windows_catalog_match(&catalog, language.UTF8String);
            if (selected) break;
        }
        if (!selected) selected = windows_catalog_match(&catalog, "en-US");
        if (selected && !selected->ambiguous) *media = *selected;
    }
    free(catalog.items);
}

/* ---- ISO mount lifecycle ---- */
typedef struct { NSString *diskDev; NSString *mountPt; NSString *shadowPath; } IsoMount;
static IsoMount g_iso_mount;

/* Attach the ISO and locate the mount point that actually contains sources/install.wim (a Windows ISO
 * exposes both ISO9660 and UDF volumes).
 *
 * CONCURRENCY: each build attaches with its OWN unique copy-on-write SHADOW file, which gives it an
 * INDEPENDENT device + mount point. hdiutil de-duplicates a plain re-attach of the same image to one
 * shared device, so without the shadow two concurrent builds would share a device and detaching one
 * would tear the ISO out from under the other. The shadow stays ~empty (we only READ install.wim) and
 * is deleted on unmount. */
static BOOL bw_mount_iso(NSString *isoPath, IsoMount *out, NSString **errOut) {
    out->diskDev = nil; out->mountPt = nil; out->shadowPath = nil;
    NSString *shadow = [NSTemporaryDirectory() stringByAppendingPathComponent:
                        [NSString stringWithFormat:@"asb-iso-%08x.shadow", arc4random()]];
    NSString *sout = nil, *serr = nil;
    int rc = run_tool(@"/usr/bin/hdiutil",
                      @[@"attach", @"-nobrowse", @"-shadow", shadow, @"-plist", isoPath],
                      &sout, &serr);
    if (rc != 0) { if (errOut) *errOut = [NSString stringWithFormat:@"hdiutil attach failed (%d): %@", rc, serr]; return NO; }
    out->shadowPath = shadow;

    NSData *d = [sout dataUsingEncoding:NSUTF8StringEncoding];
    id parsed = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:NULL];
    NSArray *ents = [parsed isKindOfClass:[NSDictionary class]] ? parsed[@"system-entities"] : nil;
    NSFileManager *fm = [NSFileManager defaultManager];
    for (NSDictionary *e in ents) {
        NSString *dev = e[@"dev-entry"];
        /* the whole-image parent has no "s<N>" suffix: record it for detach */
        if (dev && !out->diskDev &&
            [dev rangeOfString:@"s" options:0 range:NSMakeRange(@"/dev/disk".length, dev.length-@"/dev/disk".length)].location == NSNotFound)
            out->diskDev = dev;
        NSString *mp = e[@"mount-point"];
        if (mp.length) {
            NSString *wim = [mp stringByAppendingPathComponent:@"sources/install.wim"];
            if ([fm fileExistsAtPath:wim]) out->mountPt = mp;
        }
    }
    /* Fallback for detach: first dev-entry. */
    if (!out->diskDev && ents.count) out->diskDev = [ents firstObject][@"dev-entry"];
    if (!out->mountPt) {
        /* No install.wim found at any mount point; detach + fail. */
        if (out->diskDev) (void)run_tool(@"/usr/bin/hdiutil", @[@"detach", @"-force", out->diskDev], NULL, NULL);
        [[NSFileManager defaultManager] removeItemAtPath:shadow error:nil];
        out->diskDev = nil;
        out->shadowPath = nil;
        if (errOut) *errOut = @"ISO mounted but sources/install.wim not found";
        return NO;
    }
    return YES;
}

static void bw_unmount_iso(IsoMount *m) {
    if (m->diskDev) (void)run_tool(@"/usr/bin/hdiutil", @[@"detach", @"-force", m->diskDev], NULL, NULL);
    if (m->shadowPath) [[NSFileManager defaultManager] removeItemAtPath:m->shadowPath error:nil];   /* COW shadow */
    m->diskDev = nil; m->mountPt = nil; m->shadowPath = nil;
}

static NSString *g_ubuntu_disk_pending;

static void cleanup_worker(void) {
    g_cleaning_up = YES;
    unmount_and_detach(&g_mount);
    bw_unmount_iso(&g_iso_mount);
    if (g_worker_tmp) [[NSFileManager defaultManager] removeItemAtPath:g_worker_tmp error:nil];
    if (g_ubuntu_disk_pending) unlink(g_ubuntu_disk_pending.fileSystemRepresentation);
}

static BOOL extract_linux_iso(NSString *iso, NSString *cache, BOOL omarchy) {
    char temp[PATH_MAX];
    int length = snprintf(temp, sizeof(temp), "%s/asb-ubuntu-XXXXXX",
                          NSTemporaryDirectory().fileSystemRepresentation);
    if (length < 0 || (size_t)length >= sizeof(temp) || !mkdtemp(temp)) {
        emit_error(@"Could not create the Ubuntu media staging directory");
        return NO;
    }
    g_worker_tmp = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:temp length:strlen(temp)];
    if (!iso.length) {
        char path[PATH_MAX];
        emit_progress(0, @"Checking image");
        int result = omarchy ? omarchy_resolve_iso(cache.fileSystemRepresentation, temp, NULL, path)
                             : ubuntu_fetch_iso(cache.fileSystemRepresentation, temp, path);
        if (result) {
            image_download_error(result, omarchy ? "Omarchy " OMARCHY_SERIES ".x" : "Ubuntu Desktop");
            return NO;
        }
        iso = [NSFileManager.defaultManager stringWithFileSystemRepresentation:path length:strlen(path)];
    } else if (omarchy && omarchy_resolve_iso(cache.fileSystemRepresentation, temp, iso.fileSystemRepresentation, NULL)) {
        emit_error(@"Expected an official Omarchy " @OMARCHY_SERIES @".x ARM64 ISO");
        return NO;
    }
    NSArray *files = omarchy ? @[
        @"EFI/BOOT/BOOTAA64.EFI", @OMARCHY_ROOT, @"boot/grub/grub.cfg", @"boot/*.uuid",
        @OMARCHY_BOOT @"vmlinuz-linux-omarchy", @OMARCHY_BOOT @"initramfs-linux-omarchy.img"
    ] : @[
        @".disk/info", @"dists/" @UBUNTU_CODENAME @"/Release", @"dists/" @UBUNTU_CODENAME @"/main/binary-*/Packages*",
        @"casper/minimal.squashfs", @"dists/" @UBUNTU_CODENAME @"/Release.gpg", @"pool/main/*/*/*.deb"
    ];
    NSArray *args = @[@"-xf", iso, @"-C", g_worker_tmp, @"--no-same-owner", @"--no-same-permissions"];
    NSString *error = nil;
    emit_status(omarchy ? @"Reading Omarchy ISO" : @"Reading Ubuntu ISO");
    if (run_tool(@"/usr/bin/tar", [args arrayByAddingObjectsFromArray:files], NULL, &error) != 0) {
        emit_error(error ?: @"Cannot extract the Linux ISO");
        return NO;
    }
    return YES;
}

static int ubuntu_mac_tar(const char *archive, const char *directory, int strip_root, const char *member) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *source = [files stringWithFileSystemRepresentation:archive length:strlen(archive)];
    NSString *target = [files stringWithFileSystemRepresentation:directory length:strlen(directory)];
    NSArray *args = @[@"-xf", source, @"-C", target, @"--no-same-owner", @"--no-same-permissions"];
    if (strip_root) args = [args arrayByAddingObject:@"--strip-components=1"];
    if (member) args = [args arrayByAddingObject:@(member)];
    NSString *error = nil;
    int result = run_tool(@"/usr/bin/tar", args, NULL, &error);
    if (result != 0 && error.length) emit_log(error);
    return result;
}

static int stage_guest_source(void *context, const char *source, const char *destination, int tree) {
    char target[UBUNTU_ARCHIVE_PATH];
    if (ubuntu_archive_join(target, "/opt/appsandbox", destination) != 0) return -1;
    int result = tree ? ubuntu_stage_tree(context, source, target, check_cancelled)
                      : ubuntu_stage_file(context, source, target, check_cancelled);
    if (result != 0) emit_log([NSString stringWithFormat:@"Could not stage Linux guest source %s", source]);
    return result;
}

void prefetch_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    emit_log([[NSString alloc] initWithFormat:@(format) arguments:args]);
    va_end(args);
}

int prefetch_http_attempt(const char *url, const char *path, char *reason, size_t capacity) {
    check_cancelled();
    @autoreleasepool {
        NSURL *source = [NSURL URLWithString:@(url)];
        if (!source) {
            snprintf(reason, capacity, "Invalid URL");
            return -1;
        }
        dispatch_semaphore_t complete = dispatch_semaphore_create(0);
        __block NSData *downloaded = nil;
        __block NSError *failure = nil;
        __block NSInteger status = 0;
        NSURLSessionDataTask *task = [NSURLSession.sharedSession dataTaskWithURL:source
            completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                if ([response isKindOfClass:NSHTTPURLResponse.class]) status = [(NSHTTPURLResponse *)response statusCode];
                if (!error && status == 200) downloaded = data;
                else failure = error;
                dispatch_semaphore_signal(complete);
            }];
        [task resume];
        for (int elapsed = 0; elapsed < 180; ++elapsed) {
            if (dispatch_semaphore_wait(complete, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0) {
                if (failure) {
                    snprintf(reason, capacity, "%s %ld: %s", failure.domain.UTF8String,
                             (long)failure.code, failure.localizedDescription.UTF8String);
                    if ([failure.domain isEqualToString:NSURLErrorDomain]) {
                        switch (failure.code) {
                            case NSURLErrorTimedOut:
                            case NSURLErrorCannotFindHost:
                            case NSURLErrorDNSLookupFailed:
                            case NSURLErrorCannotConnectToHost:
                            case NSURLErrorNetworkConnectionLost:
                            case NSURLErrorNotConnectedToInternet:
                            case NSURLErrorBadServerResponse:
                            case NSURLErrorCannotParseResponse:
                                return PREFETCH_TRANSIENT;
                        }
                    }
                    return -1;
                }
                if (status != 200) {
                    snprintf(reason, capacity, "HTTP %ld", (long)status);
                    return status ? (int)status : PREFETCH_TRANSIENT;
                }
                if (!downloaded.length) {
                    snprintf(reason, capacity, "Empty response");
                    return PREFETCH_TRANSIENT;
                }
                NSError *writeError = nil;
                if ([downloaded writeToFile:@(path) options:NSDataWritingAtomic error:&writeError]) return 0;
                snprintf(reason, capacity, "%s", writeError.localizedDescription.UTF8String ?: "File write failed");
                return -1;
            }
            check_cancelled();
        }
        [task cancel];
        snprintf(reason, capacity, "Linux download timed out");
        return PREFETCH_TRANSIENT;
    }
}

static int download_ubuntu_source(const char *url, const char *path) {
    char source[320];
    int length = snprintf(source, sizeof(source), "https://" UBUNTU_SOURCE_HOST "%s", url);
    return length < 0 || length >= sizeof(source) ? -1 : prefetch_http_download(source, path);
}

static BOOL write_ubuntu_esp(blockio_t *disk, gpt_linux_layout_t layout, NSString *loader,
                             const char *rootUUID) {
    NSData *grub = [NSData dataWithContentsOfFile:loader];
    char redirect[256];
    int length = ubuntu_efi_redirect(rootUUID, redirect, sizeof(redirect));
    if (!grub.length || length < 0) return NO;

    fat32_writer_t *esp = fat32_open(disk, layout.esp_start_lba, layout.esp_count_lba, "ESP");
    if (!esp) return NO;
    int result = fat32_addfile(esp, "/" UBUNTU_EFI_BOOT UBUNTU_EFI_FALLBACK, grub.bytes, grub.length);
    result |= fat32_addfile(esp, "/" UBUNTU_EFI_BOOT UBUNTU_EFI_CONFIG, redirect, (size_t)length);
    result |= fat32_addfile(esp, "/" UBUNTU_EFI_VENDOR UBUNTU_EFI_CONFIG, redirect, (size_t)length);
    return fat32_close(esp) == 0 && result == 0;
}

static void ubuntu_raw_progress(int percent, const char *step) {
    emit_progress(percent, @(step));
}

static int cmd_build_ubuntu(int argc, char **argv) {
    NSString *iso = nil, *output = nil, *cache = nil, *tag = nil, *manifest = nil;
    BOOL gpuRuntime = NO, omarchy = NO;
    unsigned long diskGb = 40;
    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--omarchy")) { omarchy = YES; continue; }
        if (!strcmp(argv[i], "--gpu-runtime")) {
            gpuRuntime = YES;
            continue;
        }
        if (i + 1 >= argc) return 64;
        const char *option = argv[i];
        NSString *value = @(argv[++i]);
        if (!strcmp(option, "--iso")) iso = value;
        else if (!strcmp(option, "--out")) output = value;
        else if (!strcmp(option, "--cache-dir")) cache = value;
        else if (!strcmp(option, "--tag")) tag = value;
        else if (!strcmp(option, "--stage")) manifest = value;
        else if (!strcmp(option, "--disk-gb")) {
            char *end;
            diskGb = strtoul(argv[i], &end, 10);
            if (*argv[i] < '1' || *argv[i] > '9' || *end || diskGb < 16 || diskGb > INT_MAX) return 64;
        } else return 64;
    }
    if (!output.length || !cache.length || !manifest.length ||
        !ubuntu_archive_valid_tag(tag.UTF8String)) {
        emit_error(@"build-ubuntu requires --out, --stage, --cache-dir and --tag");
        return 64;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    if ([fm fileExistsAtPath:output]) {
        emit_error(@"Linux destination disk already exists");
        return 1;
    }
    if (ubuntu_stage_manifest(NULL, manifest.fileSystemRepresentation, 1, check_cancelled) != 0) {
        emit_error(@"Linux staging manifest must provide a valid admin user and a SHA-512 password hash");
        return 1;
    }
    if (!extract_linux_iso(iso, cache, omarchy)) return 1;

    ubuntu_media_t media = {0};
    const char *error;
    if (!omarchy && ubuntu_media_open(g_worker_tmp.fileSystemRepresentation, IP_DEB_ARCH_A, &media, &error) != 0) {
        emit_error(@(error));
        return 1;
    }

    emit_status(@"Preparing Linux guest sources and boot loader");
    NSString *client = [g_worker_tmp stringByAppendingPathComponent:@"appsandbox"];
    NSString *dxgkrnl = [g_worker_tmp stringByAppendingPathComponent:@"dxgkrnl"];
    NSString *grubRoot = [g_worker_tmp stringByAppendingPathComponent:@"grub"];
    NSString *grub = [grubRoot stringByAppendingPathComponent:@UBUNTU_GRUB_MONOLITHIC];
    if (omarchy) grub = [g_worker_tmp stringByAppendingPathComponent:@"EFI/BOOT/BOOTAA64.EFI"];
    int sourcePolicy = UBUNTU_SOURCE_REQUIRE_ALL_AGENT_FILES | (omarchy ? UBUNTU_SOURCE_OMARCHY : 0);
    int saveClient = 0, saveDxg = 0;
    if (![fm createDirectoryAtPath:cache withIntermediateDirectories:YES attributes:nil error:nil] ||
        ubuntu_fetch_source(UBUNTU_SOURCE_CLIENT, tag.UTF8String, cache.fileSystemRepresentation,
            client.fileSystemRepresentation, sourcePolicy, &saveClient, ubuntu_mac_tar, download_ubuntu_source) != 0 ||
        ubuntu_fetch_source(UBUNTU_SOURCE_DXGKRNL, ASB_LINUX_DXGKRNL_TAG_A, cache.fileSystemRepresentation,
            dxgkrnl.fileSystemRepresentation, 0, &saveDxg, ubuntu_mac_tar, download_ubuntu_source) != 0 ||
        (!omarchy && ubuntu_extract_deb(g_worker_tmp.fileSystemRepresentation, UBUNTU_GRUB_UNSIGNED_POOL,
            UBUNTU_GRUB_UNSIGNED_PREFIX, grubRoot.fileSystemRepresentation, ubuntu_mac_tar) != 0) ||
        ![fm fileExistsAtPath:grub]) {
        sqfs_close(media.rootfs);
        emit_error(@"Could not prepare Linux guest sources or the ISO's GRUB boot loader");
        return 1;
    }
    if (saveClient) ubuntu_cache_source(UBUNTU_SOURCE_CLIENT, tag.UTF8String,
        cache.fileSystemRepresentation, client.fileSystemRepresentation);
    if (saveDxg) ubuntu_cache_source(UBUNTU_SOURCE_DXGKRNL, ASB_LINUX_DXGKRNL_TAG_A,
        cache.fileSystemRepresentation, dxgkrnl.fileSystemRepresentation);

    NSString *runtime = [g_worker_tmp stringByAppendingPathComponent:@"wsl-deps"];
    if (gpuRuntime) {
        emit_status(@"Preparing Linux GPU userspace packages");
        if (ubuntu_archive_mkdir(runtime.fileSystemRepresentation) != 0 ||
            ubuntu_prefetch_mesa(client.fileSystemRepresentation, ASB_LINUX_MESA_TAG_A,
                g_worker_tmp.fileSystemRepresentation, 0, prefetch_http_download, prefetch_sha256_file) != 0 ||
            ubuntu_prefetch_wsl_deps(runtime.fileSystemRepresentation, g_worker_tmp.fileSystemRepresentation,
                ubuntu_mac_tar, prefetch_http_download) != 0) {
            sqfs_close(media.rootfs);
            emit_error(@"Could not prepare the Linux GPU userspace packages");
            return 1;
        }
    }

    if (!omarchy) emit_status(@"Preparing Ubuntu guest build packages");
    NSString *apt = [g_worker_tmp stringByAppendingPathComponent:@"local-apt-extras"];
    if (!omarchy && (![fm createDirectoryAtPath:apt withIntermediateDirectories:NO attributes:nil error:nil] ||
        ubuntu_prefetch_build_deps(UBUNTU_CODENAME, media.kernel_version, apt.fileSystemRepresentation,
            NULL, g_worker_tmp.fileSystemRepresentation, &media, UBUNTU_BOOT_QEMU,
            prefetch_http_download, prefetch_sha256_file) != 0)) {
        sqfs_close(media.rootfs);
        emit_error(@"Could not prepare the Ubuntu guest build packages");
        return 1;
    }

    char temp[PATH_MAX];
    int length = snprintf(temp, sizeof(temp), "%s.build-XXXXXX", output.fileSystemRepresentation);
    int fd = length < 0 || (size_t)length >= sizeof(temp) ? -1 : mkstemp(temp);
    if (fd < 0) {
        sqfs_close(media.rootfs);
        emit_error(@"Could not create the Linux disk in its output directory");
        return 1;
    }
    close(fd);
    g_ubuntu_disk_pending = [fm stringWithFileSystemRepresentation:temp length:strlen(temp)];
    blockio_t *disk = blockio_create(temp, (uint64_t)diskGb << 30);
    gpt_linux_layout_t layout;
    if (!disk || gpt_write_linux(disk, UBUNTU_ESP_MIB, &layout) != 0 || blockio_flush(disk) != 0) {
        sqfs_close(media.rootfs);
        blockio_close(disk);
        emit_error(@"Could not partition the Linux disk");
        return 1;
    }

    uint64_t inodes = omarchy ? OMARCHY_INODES : (uint64_t)sqfs_sb(media.rootfs)->inode_count * 2 + 4096;
    ext4_writer_t *root = inodes <= UINT32_MAX ?
        ext4_writer_open(disk, layout.root_start_lba, layout.root_count_lba, (uint32_t)inodes) : NULL;
    if (!root) {
        sqfs_close(media.rootfs);
        blockio_close(disk);
        emit_error(@"Could not initialize the Linux root filesystem");
        return 1;
    }

    char uuid[40];
    ext4_writer_set_label(root, UBUNTU_ROOT_LABEL);
    ext4_writer_get_uuid_text(root, uuid, sizeof(uuid));
    emit_progress(10, @"Building rootfs");
    BOOL success = omarchy
        ? omarchy_stage_root(root, g_worker_tmp.fileSystemRepresentation, cache.fileSystemRepresentation,
                             g_worker_tmp.fileSystemRepresentation, ubuntu_mac_tar, uuid, UBUNTU_BOOT_QEMU, check_cancelled) == 0
        : ubuntu_ingest_rootfs(root, media.rootfs, ubuntu_raw_progress) == 0;
    sqfs_close(media.rootfs);
    if (success) {
        emit_progress(78, omarchy ? @"Staging Omarchy provisioning" : @"Staging Ubuntu provisioning");
        success = ubuntu_stage_guest_sources(client.fileSystemRepresentation, dxgkrnl.fileSystemRepresentation,
                sourcePolicy, stage_guest_source, root) == 0 &&
            (omarchy || (ubuntu_stage_iso_apt(root, g_worker_tmp.fileSystemRepresentation, check_cancelled) == 0 &&
            ubuntu_stage_tree(root, apt.fileSystemRepresentation, UBUNTU_LOCAL_APT_EXTRAS, check_cancelled) == 0 &&
            ubuntu_write_boot_config(root, media.kernel_version, UBUNTU_BOOT_QEMU) == 0)) &&
            ubuntu_install_firstboot(root, UBUNTU_BOOT_QEMU, omarchy ? LINUX_OMARCHY : LINUX_UBUNTU) == 0 &&
            ubuntu_stage_manifest(root, manifest.fileSystemRepresentation, 1, check_cancelled) == 0;
    }
    if (success && gpuRuntime) {
        emit_progress(89, @"Staging Linux GPU runtime");
        NSString *mesa = [g_worker_tmp stringByAppendingPathComponent:@"wsl-mesa.tar.zst"];
        NSString *mesaManifest = [g_worker_tmp stringByAppendingPathComponent:@"mesa-source-version.json"];
        success = ubuntu_stage_tree(root, runtime.fileSystemRepresentation, "/opt/appsandbox/wsl-deps", check_cancelled) == 0 &&
            ubuntu_stage_file(root, mesa.fileSystemRepresentation,
                "/opt/appsandbox/wsl-mesa.tar.zst", check_cancelled) == 0 &&
            ubuntu_stage_file(root, mesaManifest.fileSystemRepresentation,
                "/opt/appsandbox/mesa-source-version.json", check_cancelled) == 0;
    }
    if (ext4_writer_close(root) != 0) success = NO;
    if (success) {
        emit_progress(92, @"Installing Linux boot loader");
        success = write_ubuntu_esp(disk, layout, grub, uuid);
    }
    if (blockio_close(disk) != 0) success = NO;
    if (!success) {
        emit_error(@"Could not complete the Linux raw disk");
        return 1;
    }

    check_cancelled();
    if (renamex_np(temp, output.fileSystemRepresentation, RENAME_EXCL) != 0) {
        emit_error([NSString stringWithFormat:@"Could not publish the Linux disk: %s", strerror(errno)]);
        return 1;
    }
    g_ubuntu_disk_pending = nil;
    emit_progress(100, @"Disk complete");
    emit_done(output);
    return 0;
}

/* win_disk_build progress -> PROGRESS/STATUS lines. */
static void bw_progress(int pct, const char *msg) {
    emit_progress(pct, msg ? [NSString stringWithUTF8String:msg] : @"");
}

static NSArray<NSString *> *bw_gpu_driver_files(void) {
    return @[@"asb_umd12.dll", @"asb_video_decoder.dll", @"asb-dxcompiler-arm64.dll", @"asb-dxcompiler-x64.dll"];
}

static NSArray<NSString *> *bw_gpu_mesa_files(void) {
    return @[@"appsandbox-mesa-opengl32.dll", @"gallium_wgl.dll", @"opengl32.dll", @"z-1.dll",
             @"dxil.dll", @"vulkan_dzn.dll", @"dzn_icd.json", @"opengl32-mesa-arm64x.dll",
             @"appsandbox-mesa-opengl32-x64.dll", @"gallium_wgl_x64.dll",
             @"appsandbox-mesa-dxil-x64.dll", @"vulkan_dzn-x64.dll", @"dzn_icd-x64.json"];
}

static NSDictionary<NSString *, NSArray<NSString *> *> *bw_gpu_payload_files(void) {
    return @{@"gpu": bw_gpu_driver_files(), @"win-mesa-gl": bw_gpu_mesa_files()};
}

static NSDictionary *bw_gpu_hashes(NSString *resources) {
    NSData *data = [NSData dataWithContentsOfFile:[resources stringByAppendingPathComponent:@"gpu/sha256.json"]];
    id hashes = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    return [hashes isKindOfClass:NSDictionary.class] ? hashes : nil;
}

static BOOL bw_validate_gpu_payload(NSString *resources) {
    NSDictionary *hashes = bw_gpu_hashes(resources);
    if (![hashes isKindOfClass:NSDictionary.class]) {
        emit_error(@"The cached Windows ARM64 release does not contain a GPU payload manifest");
        return NO;
    }
    NSDictionary<NSString *, NSArray<NSString *> *> *files = bw_gpu_payload_files();
    for (NSString *directory in files) {
        for (NSString *file in files[directory]) {
            NSString *entry = [NSString stringWithFormat:@"%@/%@", directory, file];
            id expected = hashes[entry];
            NSString *actual = bw_sha256_file([resources stringByAppendingPathComponent:entry]);
            if (![expected isKindOfClass:NSString.class] || !actual || ![actual isEqualToString:expected]) {
                emit_error([NSString stringWithFormat:@"The cached Windows ARM64 GPU payload failed validation: %@", entry]);
                return NO;
            }
        }
    }
    return YES;
}

static BOOL bw_extract_gpu_entry(NSString *zip, NSString *directory, NSString *entry) {
    NSString *destination = [directory stringByAppendingPathComponent:entry];
    int fd = open(destination.fileSystemRepresentation,
                  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return NO;
    NSString *member = [@"resources" stringByAppendingPathComponent:entry];
    int status = run_tool_to_fd(@"/usr/bin/unzip", @[@"-p", zip, member], fd, NULL, NULL);
    if (status == 11 && ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0) {
        NSString *windows = [member stringByReplacingOccurrencesOfString:@"/" withString:@"\\\\"];
        status = run_tool_to_fd(@"/usr/bin/unzip", @[@"-p", zip, windows], fd, NULL, NULL);
    }
    struct stat result;
    BOOL extracted = status == 0 && fstat(fd, &result) == 0 && result.st_size > 0;
    close(fd);
    if (!extracted) unlink(destination.fileSystemRepresentation);
    return extracted;
}

static int cmd_stage_windows_gpu(NSString *zip, NSString *directory) {
    struct stat root;
    if (!zip.isAbsolutePath || !directory.isAbsolutePath ||
        lstat(directory.fileSystemRepresentation, &root) != 0 ||
        !S_ISDIR(root.st_mode) || root.st_uid != geteuid() || (root.st_mode & 0777) != 0700) {
        emit_error(@"Invalid Windows GPU staging directory or archive path");
        return 2;
    }
    NSDictionary<NSString *, NSArray<NSString *> *> *files = bw_gpu_payload_files();
    for (NSString *folder in files) {
        NSString *path = [directory stringByAppendingPathComponent:folder];
        if (mkdir(path.fileSystemRepresentation, 0755) != 0) {
            emit_error(@"Cannot create Windows GPU staging folders");
            return 3;
        }
    }
    if (!bw_extract_gpu_entry(zip, directory, @"gpu/sha256.json")) {
        emit_error(@"The cached Windows ARM64 release does not contain a GPU payload manifest");
        return 3;
    }
    for (NSString *folder in files) {
        for (NSString *file in files[folder]) {
            NSString *entry = [folder stringByAppendingPathComponent:file];
            if (!bw_extract_gpu_entry(zip, directory, entry)) {
                emit_error([NSString stringWithFormat:@"The cached Windows ARM64 release is missing %@", entry]);
                return 3;
            }
        }
    }
    if (!bw_validate_gpu_payload(directory)) return 3;
    emit_done(directory);
    return 0;
}

static int cmd_build_windows(int argc, char **argv) {
    NSString *cache = nil, *iso = nil, *out = nil, *sshMsi = nil, *signedZip = nil, *netkvmZip = nil, *vioscsiZip = nil;
    NSString *vmName = @"WIN11-VM", *user = @"user", *pass = @"test123";
    NSString *provDir = nil;   /* host-generated unattend.xml/setup.cmd/SetupComplete.cmd (password encoded host-side) */
    NSMutableArray<NSString *> *preferredLanguages = [NSMutableArray array];
    NSString *lang = @"";   /* empty => auto-detect from the install.wim XML (else en-US) */
    BOOL isTemplate = NO, resourcesOnly = NO, explicitIndex = NO;
    int diskGb = 64, imageIdx = 1, testMode = 1;   /* testMode optional (mirrors Windows disk builder) */
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--template") == 0) isTemplate = YES;
        else if (strcmp(argv[i], "--resources-iso") == 0) resourcesOnly = YES;
        else if (strcmp(argv[i], "--cache-dir") == 0 && i+1 < argc) cache = @(argv[++i]);
        else if (strcmp(argv[i], "--iso") == 0 && i+1 < argc) iso = @(argv[++i]);
        else if (strcmp(argv[i], "--out") == 0 && i+1 < argc) out = @(argv[++i]);
        else if (strcmp(argv[i], "--signed-payload-zip") == 0 && i+1 < argc) signedZip = @(argv[++i]);
        else if (strcmp(argv[i], "--netkvm-zip") == 0 && i+1 < argc) netkvmZip = @(argv[++i]);
        else if (strcmp(argv[i], "--vioscsi-zip") == 0 && i+1 < argc) vioscsiZip = @(argv[++i]);
        else if (strcmp(argv[i], "--ssh-msi") == 0 && i+1 < argc) sshMsi = @(argv[++i]);
        else if (strcmp(argv[i], "--vm-name") == 0 && i+1 < argc) vmName = @(argv[++i]);
        else if (strcmp(argv[i], "--user") == 0 && i+1 < argc) user = @(argv[++i]);
        else if (strcmp(argv[i], "--pass") == 0 && i+1 < argc) pass = @(argv[++i]);
        else if (strcmp(argv[i], "--prov-dir") == 0 && i+1 < argc) provDir = @(argv[++i]);
        else if (strcmp(argv[i], "--lang") == 0 && i+1 < argc) lang = @(argv[++i]);
        else if (strcmp(argv[i], "--preferred-language") == 0 && i+1 < argc) [preferredLanguages addObject:@(argv[++i])];
        else if (strcmp(argv[i], "--disk-gb") == 0 && i+1 < argc) diskGb = atoi(argv[++i]);
        else if (strcmp(argv[i], "--image-index") == 0 && i+1 < argc) { imageIdx = atoi(argv[++i]); explicitIndex = YES; }
        else if (strcmp(argv[i], "--test-mode") == 0 && i+1 < argc) testMode = atoi(argv[++i]);
    }
    if ((!resourcesOnly && !iso.length && !cache.length) || !out || !signedZip || (resourcesOnly && !provDir)) {
        emit_error(@"build-windows: --iso or --cache-dir, --out and --signed-payload-zip are required");
        return 2;
    }
    NSFileManager *fm = [NSFileManager defaultManager];

    /* 1) temp staging dir for the generated answer file + scripts */
    char staging[PATH_MAX];
    int length = snprintf(staging, sizeof staging, "%s/asb-winbuild-XXXXXX", NSTemporaryDirectory().fileSystemRepresentation);
    if (length < 0 || (size_t)length >= sizeof staging || !mkdtemp(staging)) {
        emit_error(@"Cannot create Windows staging directory");
        return 3;
    }
    NSString *tmp = [fm stringWithFileSystemRepresentation:staging length:strlen(staging)];
    g_worker_tmp = tmp;

    /* The base guest payload comes from the downloaded, signed release zip. Extract the whole zip
     * into this per-build temp (its own tmp, so concurrent creates
     * never collide). A full extract (not a path-filtered subset) is required because the Windows-built
     * zip stores entries with backslash separators that forward-slash unzip include-patterns never
     * match (unzip would exit 11 and extract nothing); a full extract makes Info-ZIP rewrite the
     * backslashes into real resources/ + drivers/ subdirs. Such zips make unzip exit 1 (warning), so
     * the exit code is not a reliable signal -- the probe file decides. binDir holds the signed EXEs;
     * drvDir holds the signed drivers (VDD/VAD/SHM) + devcon. */
    NSString *signedDir = [tmp stringByAppendingPathComponent:@"signed"];
    BOOL automatic = !resourcesOnly && !iso.length;
    if (automatic && lang.length && !preferredLanguages.count) [preferredLanguages addObject:lang];
    __block WindowsMedia windowsFile = {0};
    if (automatic) emit_progress(0, @"Checking image");
    dispatch_apply(automatic ? 2 : 1, DISPATCH_APPLY_AUTO, ^(size_t i) {
        if (i) bw_windows_catalog(preferredLanguages.count ? preferredLanguages : NSLocale.preferredLanguages, &windowsFile);
        else (void)run_tool(@"/usr/bin/unzip", @[@"-o", @"-q", signedZip, @"-d", signedDir], NULL, NULL);
    });
    NSString *binDir = [signedDir stringByAppendingPathComponent:@"resources"];
    NSString *drvDir = [signedDir stringByAppendingPathComponent:@"drivers"];
    NSString *devconPath = [drvDir stringByAppendingPathComponent:@"devcon.exe"];
    if (![fm fileExistsAtPath:[binDir stringByAppendingPathComponent:@"appsandbox-agent.exe"]]) {
        [fm removeItemAtPath:tmp error:nil];
        emit_error(@"build-windows: signed payload zip did not yield resources/appsandbox-agent.exe");
        return 3;
    }
    emit_log(@"using downloaded signed guest payload");
    /* NetKVM (virtio-net) ships in its own small vendored zip (BSD-3-Clause), pulled + cached
     * separately because it changes independently of the signed release. Best-effort: a VM without it
     * still comes online over ivshmem (it just has no guest network). The zip is flat -- extract into
     * netkvmDir and stage from there below. */
    NSString *netkvmDir = nil;
    if (netkvmZip.length && [fm fileExistsAtPath:netkvmZip]) {
        netkvmDir = [tmp stringByAppendingPathComponent:@"netkvm"];
        (void)run_tool(@"/usr/bin/unzip", @[@"-o", @"-q", netkvmZip, @"-d", netkvmDir], NULL, NULL);
        if (![fm fileExistsAtPath:[netkvmDir stringByAppendingPathComponent:@"netkvm.sys"]]) {
            emit_log(@"netkvm zip extract failed; VM will build without a network driver");
            netkvmDir = nil;
        }
    } else {
        emit_log(@"no netkvm zip provided; VM will build without a network driver");
    }

    NSString *vioscsiDir = nil;
    if (vioscsiZip) {
        vioscsiDir = [tmp stringByAppendingPathComponent:@"vioscsi"];
        int result = run_tool(@"/usr/bin/unzip", @[@"-o", @"-q", vioscsiZip, @"-d", vioscsiDir], NULL, NULL);
        NSDictionary<NSString *, NSString *> *hashes = @{
            @"vioscsi.inf": @"945c15ddf303c9f354160a4e89aeaca0ffde63f67a5c2420d4448706617136e8",
            @"vioscsi.sys": @"dd9e4626d904f58494ca9569f674f12cdfb080fc7a8269111e8bb34b7913d970",
            @"vioscsi.cat": @"8051fd81961af6160b440d2543d30e17c5d9d63507b220e5e735ba5b67a12a61",
        };
        for (NSString *file in hashes) {
            NSString *actual = bw_sha256_file([vioscsiDir stringByAppendingPathComponent:file]);
            if (!actual || ![actual isEqualToString:hashes[file]]) result = -1;
        }
        if (result != 0) {
            [fm removeItemAtPath:tmp error:nil];
            emit_error(@"The ARM64 VirtIO SCSI driver package failed validation");
            return 3;
        }
    }

    NSString *wim = nil;
    if (!resourcesOnly) {
        if (!iso.length) {
            char path[PATH_MAX];
            int result = windows_fetch_esd(&windowsFile, cache.fileSystemRepresentation, path);
            if (result) {
                image_download_error(result, "Windows 11 Home");
                return 4;
            }
            iso = [fm stringWithFileSystemRepresentation:path length:strlen(path)];
            emit_log([NSString stringWithFormat:@"Microsoft Windows 11 Home %s %s", WINDOWS_ARCH, windowsFile.language]);
            explicitIndex = NO;
        }
        BOOL esd = [iso.pathExtension.lowercaseString isEqualToString:@"esd"];
        if (esd) {
            wim = iso;
        } else {
            emit_progress(2, @"Mounting ISO");
            NSString *err = nil;
            if (!bw_mount_iso(iso, &g_iso_mount, &err)) {
                emit_error(err);
                return 4;
            }
            wim = [g_iso_mount.mountPt stringByAppendingPathComponent:@"sources/install.wim"];
            emit_log([NSString stringWithFormat:@"install.wim: %@", wim]);
        }
        wim_t *source = wim_open(wim.fileSystemRepresentation);
        if (!source) {
            emit_error(@"Could not open the Windows installation image");
            return 4;
        }
        if (esd && explicitIndex && (imageIdx < 1 || (uint32_t)imageIdx > wim_image_count(source))) {
            wim_close(source);
            emit_error(@"Invalid ESD image index");
            return 4;
        }
        if (esd && !explicitIndex) {
            imageIdx = (int)wim_home_arm64(source);
            if (!imageIdx) {
                wim_close(source);
                emit_error(@"Could not find Windows 11 Home ARM64 in the ESD");
                return 4;
            }
            emit_log([NSString stringWithFormat:@"Windows 11 Home ARM64, ESD image %d", imageIdx]);
        }
        if (automatic || !lang.length) {
            char lbuf[32];
            NSString *detected = nil;
            if (!wim_image_default_language(source, (uint32_t)imageIdx, lbuf, sizeof lbuf) &&
                ((lbuf[0] >= 'A' && lbuf[0] <= 'Z') || (lbuf[0] >= 'a' && lbuf[0] <= 'z')))
                detected = @(lbuf);
            NSString *expected = @(windowsFile.language);
            if (automatic && ![detected.lowercaseString isEqualToString:expected.lowercaseString]) {
                wim_close(source);
                emit_error(@"The Windows image language does not match Microsoft's catalog");
                return 4;
            }
            if (!lang.length) {
                lang = detected ?: @"en-US";
                if (detected) emit_lang(lang);
                else emit_log(@"Image language not detected; using en-US");
            }
        }
        wim_close(source);
    }

    /* Provisioning files. In the daemon flow they are generated IN-PROCESS by the host (the password
     * is encoded there via the shared asb_provision_unattend and never reaches this child) and handed
     * over via --prov-dir -- the exact mirror of the Windows backend, where vhdx_create_thread
     * generates unattend.xml/setup.cmd/SetupComplete.cmd and iso-patch.exe only consumes the --stage
     * manifest. Direct CLI use (no --prov-dir) falls back to generating them here from
     * --pass/--user/--vm-name/--lang. */
    NSString *provBase = provDir.length ? provDir : tmp;
    NSString *unattend = [provBase stringByAppendingPathComponent:@"unattend.xml"];
    NSString *setupCmd = [provBase stringByAppendingPathComponent:@"setup.cmd"];
    NSString *setupComplete = [provBase stringByAppendingPathComponent:@"SetupComplete.cmd"];
    /* SSH MSI basename: staged to \Windows\AppSandbox\<basename> in the manifest below; SetupComplete
     * (generated host-side in --prov-dir mode, or here otherwise) references it to install OpenSSH. */
    NSString *sshMsiName = (sshMsi.length && [fm fileExistsAtPath:sshMsi]) ? sshMsi.lastPathComponent : nil;
    if (provDir.length) {
        /* Host generated them; the language is still auto-detected below and reported via LANG: so the
         * host re-generates unattend.xml in place before we stage it. Just verify they exist. */
        for (NSString *p in @[unattend, setupCmd, setupComplete]) {
            if (![fm fileExistsAtPath:p]) {
                bw_unmount_iso(&g_iso_mount);
                [fm removeItemAtPath:tmp error:nil];
                emit_error([NSString stringWithFormat:@"prov-dir missing %@", p.lastPathComponent]);
                return 3;
            }
        }
    } else {
        bw_progress(3, "Generating answer file + setup scripts");
        /* Generate the provisioning files via the SHARED generator (same source the Windows backend
         * uses -- no mac/pc fork). testMode is the caller's choice (mirrors the Windows disk builder,
         * which passes config.test_mode): when on it bakes `bcdedit /set testsigning on` so the
         * test-signed guest drivers load. arm64. */
        BOOL scriptsOK = NO;
        {
            FILE *fu = fopen(unattend.fileSystemRepresentation, "wb");
            FILE *fs = fopen(setupCmd.fileSystemRepresentation, "wb");
            FILE *fc = fopen(setupComplete.fileSystemRepresentation, "wb");
            if (fu && fs && fc) {
                if (isTemplate) asb_provision_unattend_template(fu, vmName.UTF8String, "arm64", testMode, 1);
                else asb_provision_unattend(fu, vmName.UTF8String, user.UTF8String, pass.UTF8String,
                                       "arm64", testMode, /*is_arm64=*/1, lang.UTF8String, NULL);
                asb_provision_setup_cmd(fs, 1, resourcesOnly);
                asb_provision_setupcomplete(fc, sshMsiName.length ? sshMsiName.UTF8String : NULL, resourcesOnly);
                scriptsOK = YES;
            }
            if (fu) fclose(fu);
            if (fs) fclose(fs);
            if (fc) fclose(fc);
        }
        if (!scriptsOK) {
            bw_unmount_iso(&g_iso_mount);
            [fm removeItemAtPath:tmp error:nil];
            emit_error(@"failed to write staging scripts"); return 3;
        }
    }

    /* 2) build the manifest: "<host-src>\t<guest-dest>" (mirrors generate_vhdx_manifest) */
    NSString *manifest = [tmp stringByAppendingPathComponent:@"manifest.tsv"];
    FILE *mf = fopen(manifest.fileSystemRepresentation, "w");
    if (!mf) { bw_unmount_iso(&g_iso_mount); [fm removeItemAtPath:tmp error:nil]; emit_error(@"cannot open manifest"); return 3; }
    int n = 0;
    n += bw_manifest_add(mf, unattend,      "\\Windows\\Panther\\unattend.xml");
    if (vioscsiDir && !resourcesOnly) {
        for (NSString *file in @[@"vioscsi.inf", @"vioscsi.sys", @"vioscsi.cat"]) {
            n += bw_manifest_add(mf, [vioscsiDir stringByAppendingPathComponent:file],
                [NSString stringWithFormat:@"\\Windows\\System32\\DriverStore\\FileRepository\\%s\\%@",
                 ASB_VIOSCSI_DRIVER_PACKAGE, file].UTF8String);
        }
        n += 2;
    }
    if (vioscsiDir) {
        n += bw_manifest_add(mf, [vioscsiDir stringByAppendingPathComponent:@"virtio-win_license.txt"],
                             "\\Windows\\AppSandbox\\drivers\\vioscsi_license.txt");
    }
    n += bw_manifest_add(mf, setupCmd,      "\\Windows\\AppSandbox\\setup.cmd");
    n += bw_manifest_add(mf, setupComplete, "\\Windows\\Setup\\Scripts\\SetupComplete.cmd");
    /* agent + channel helper EXEs (existence-gated -- mirrors generate_vhdx_manifest's bin set;
     * appsandbox-displays.exe is staged when present in the payload). */
    const char *bins[] = { "appsandbox-agent.exe", "appsandbox-input.exe", "appsandbox-displays.exe",
                           "appsandbox-clipboard.exe", "appsandbox-clipboard-reader.exe",
                           "appsandbox-audio.exe" };
    for (size_t i = 0; i < sizeof(bins)/sizeof(bins[0]); i++) {
        NSString *src = [binDir stringByAppendingPathComponent:@(bins[i])];
        n += bw_manifest_add(mf, src, [NSString stringWithFormat:@"\\Windows\\AppSandbox\\%s", bins[i]].UTF8String);
    }
    /* Our signed drivers (VDD + VAD + ivshmem SHM) + their certs, from the signed payload. Existence-gated. */
    const char *drv[] = { "AppSandboxVDD.inf", "AppSandboxVDD.dll", "AppSandboxVDD.cat", "AppSandboxVDD.cer",
                          "AppSandboxVAD.inf", "AppSandboxVAD.sys", "AppSandboxVAD.cat", "AppSandboxVAD.cer",
                          "AppSandboxPad.inf", "AppSandboxPad.sys", "AppSandboxPad.cat", "AppSandboxPad.cer",
                          "AppSandboxSHM.inf", "AppSandboxSHM.sys", "AppSandboxSHM.cat", "AppSandboxSHM.cer" };
    for (size_t i = 0; i < sizeof(drv)/sizeof(drv[0]); i++) {
        NSString *src = [drvDir stringByAppendingPathComponent:@(drv[i])];
        n += bw_manifest_add(mf, src, [NSString stringWithFormat:@"\\Windows\\AppSandbox\\drivers\\%s", drv[i]].UTF8String);
    }
    /* NetKVM (virtio-net) -- vendored from virtio-win (BSD-3-Clause; license staged alongside), from its
     * own zip (netkvmDir). Mac payload only; never in the Windows-host manifest. */
    if (netkvmDir) {
        const char *nk[] = { "netkvm.inf", "netkvm.sys", "netkvm.cat", "netkvmp.exe", "virtio-win_license.txt" };
        for (size_t i = 0; i < sizeof(nk)/sizeof(nk[0]); i++) {
            NSString *src = [netkvmDir stringByAppendingPathComponent:@(nk[i])];
            n += bw_manifest_add(mf, src, [NSString stringWithFormat:@"\\Windows\\AppSandbox\\drivers\\%s", nk[i]].UTF8String);
        }
    }
    /* devcon.exe (ARM64) -- installs the root-enumerated VDD/VAD devnodes */
    if (devconPath) n += bw_manifest_add(mf, devconPath, "\\Windows\\AppSandbox\\drivers\\devcon.exe");
    /* OpenSSH MSI (downloaded at create) -- SetupComplete.cmd installs it for SSH-over-ivshmem ch7 */
    if (sshMsiName)
        n += bw_manifest_add(mf, sshMsi, [NSString stringWithFormat:@"\\Windows\\AppSandbox\\%@", sshMsiName].UTF8String);
    fclose(mf);
    emit_log([NSString stringWithFormat:@"manifest: %d file(s) to stage", n]);

    if (resourcesOnly) {
        NSError *mediaError = nil;
        NSString *media = [tmp stringByAppendingPathComponent:@"media"];
        [fm createDirectoryAtPath:media withIntermediateDirectories:YES attributes:nil error:&mediaError];
        NSString *entries = [NSString stringWithContentsOfFile:manifest encoding:NSUTF8StringEncoding error:&mediaError];
        BOOL copied = entries != nil;
        for (NSString *line in [entries componentsSeparatedByString:@"\n"]) {
            if (!line.length) continue;
            NSArray *pair = [line componentsSeparatedByString:@"\t"];
            if (pair.count != 2) { copied = NO; break; }
            NSString *guest = [pair[1] stringByReplacingOccurrencesOfString:@"\\" withString:@"/"];
            NSString *relative;
            if ([guest isEqualToString:@"/Windows/Panther/unattend.xml"]) relative = @"unattend.xml";
            else if ([guest isEqualToString:@"/Windows/AppSandbox/setup.cmd"]) relative = @"setup.cmd";
            else if ([guest isEqualToString:@"/Windows/Setup/Scripts/SetupComplete.cmd"]) relative = @"SetupComplete.cmd";
            else if ([guest hasPrefix:@"/Windows/AppSandbox/"])
                relative = [guest substringFromIndex:20];
            else { copied = NO; break; }
            NSString *destination = [media stringByAppendingPathComponent:relative];
            [fm createDirectoryAtPath:destination.stringByDeletingLastPathComponent
                 withIntermediateDirectories:YES attributes:nil error:&mediaError];
            if (![fm copyItemAtPath:pair[0] toPath:destination error:&mediaError]) { copied = NO; break; }
        }
        NSString *isoError = nil;
        int result = copied ? run_tool(@"/usr/bin/hdiutil", @[@"makehybrid", @"-iso", @"-joliet",
            @"-default-volume-name", @"APPSETUP", @"-o", out, media], NULL, &isoError) : -1;
        [fm removeItemAtPath:tmp error:nil];
        if (result != 0) {
            NSString *detail = mediaError.localizedDescription ?: isoError ?: @"Invalid staging manifest";
            emit_error([NSString stringWithFormat:@"Failed to build instance resources ISO: %@",
                [detail stringByReplacingOccurrencesOfString:@"\n" withString:@" "]]);
            return 5;
        }
        emit_done(out);
        return 0;
    }

    emit_log(@"Building Windows disk");
    int rc = win_disk_build(wim.fileSystemRepresentation,
                            out.fileSystemRepresentation,
                            (uint32_t)imageIdx,
                            (uint64_t)(diskGb > 0 ? diskGb : 64),
                            manifest.fileSystemRepresentation,
                            vioscsiDir.fileSystemRepresentation,
                            bw_progress);
    check_cancelled();

    /* 5) unmount + cleanup */
    bw_unmount_iso(&g_iso_mount);
    [fm removeItemAtPath:tmp error:nil];

    if (rc != 0) { emit_error([NSString stringWithFormat:@"win_disk_build failed (%d)", rc]); return 5; }
    emit_progress(100, @"Disk complete");
    emit_done(out);
    return 0;
}

/* ---- Entry ---- */

static void print_usage(void) {
    fprintf(stderr,
        "Usage: iso-patch-mac <subcommand> [args]\n"
        "\n"
        "Subcommands:\n"
        "  fetch-ipsw --output <path>\n"
        "      Download the latest supported macOS restore image.\n"
        "\n"
        "  install --name <vm> --vm-dir <dir> --ipsw <path>\n"
        "          --ram-mb <n> --cpus <n> --disk-gb <n>\n"
        "      Create disk image + aux storage + hardware model +\n"
        "      machine identifier, then run VZMacOSInstaller.\n"
        "\n"
        "  stage --disk <path> --manifest <path>\n"
        "      Mount the VM disk image, apply TSV manifest, unmount.\n"
        "      Must run through the elevated AppSandbox core.\n"
        "\n"
        "  build-ubuntu [--omarchy] [--iso <path>] --out <disk.img> --stage <manifest>\n"
        "               --cache-dir <dir> --tag <tag> [--disk-gb <n>]\n"
        "\n"
        "  build-windows (--iso <iso-or-esd> | --cache-dir <dir>) --out <disk.img> --signed-payload-zip <zip> [--netkvm-zip <zip>]\n"
        "                [--preferred-language <bcp47> ...] [--ssh-msi <OpenSSH .msi>] [--vm-name <n>]\n"
        "                [--user <u>] [--pass <p>] [--prov-dir <dir>] [--lang <bcp47>] [--disk-gb <n>] [--image-index <n>]\n"
        "      --prov-dir supplies host-generated unattend.xml/setup.cmd/SetupComplete.cmd (password\n"
        "      encoded host-side); without it they are generated here from --user/--pass/--vm-name.\n"
        "      Use a local ISO or ESD, or fetch Windows 11 Home with --cache-dir.\n"
        "      Repeat --preferred-language in preference order for automatic downloads.\n"
        "\n"
        "  stage-windows-gpu <cached-release.zip> <private-output-directory>\n"
        "      Stage the verified Windows GPU files for one VM run.\n"
        "\n");
}

int main(int argc, char *argv[]) {
    @autoreleasepool {
        if (geteuid() == 0 && setuid(0) != 0) {
            emit_error(@"Failed to initialize worker process credentials");
            return 1;
        }
        if (argc < 2) { print_usage(); return 64; }
        if (getpgrp() != getpid() && setpgid(0, 0) != 0) {
            emit_error(@"Failed to initialize worker process group");
            return 1;
        }
        const char *cmd = argv[1];
        if (strcmp(cmd, "stage") == 0 || strcmp(cmd, "fetch-ipsw") == 0 || strcmp(cmd, "build-windows") == 0 ||
            strcmp(cmd, "grow-disk") == 0 || strcmp(cmd, "stage-windows-gpu") == 0 ||
            strcmp(cmd, "build-ubuntu") == 0) {
            atexit(cleanup_worker);
            struct sigaction action = {0};
            action.sa_handler = cancel_on_signal;
            sigemptyset(&action.sa_mask);
            action.sa_flags = SA_RESTART;
            sigaction(SIGTERM, &action, NULL);
            sigaction(SIGINT, &action, NULL);
            signal(SIGPIPE, SIG_IGN);
        }
        if (strcmp(cmd, "stage") == 0) {
            return cmd_stage(argc - 2, argv + 2);
        }
        if (strcmp(cmd, "grow-disk") == 0 && argc == 5) {
            char *end;
            unsigned long gb = strtoul(argv[3], &end, 10);
            if (*argv[3] < '1' || *argv[3] > '9' || *end || gb > INT_MAX ||
                (strcmp(argv[4], "windows") != 0 && strcmp(argv[4], "macos") != 0 &&
                 strcmp(argv[4], "linux") != 0)) return 64;
            if (!grow_disk_image(@(argv[2]), (uint64_t)gb << 30, strcmp(argv[4], "macos") == 0, YES))
                return 1;
            emit_done(@(argv[2]));
            return 0;
        }
        if (strcmp(cmd, "fetch-ipsw") == 0) {
            return cmd_fetch_ipsw(argc - 2, argv + 2);
        }
        if (strcmp(cmd, "install") == 0) {
            return cmd_install(argc - 2, argv + 2);
        }
        if (strcmp(cmd, "build-windows") == 0) {
            return cmd_build_windows(argc - 2, argv + 2);
        }
        if (strcmp(cmd, "stage-windows-gpu") == 0 && argc == 4) {
            return cmd_stage_windows_gpu(@(argv[2]), @(argv[3]));
        }
        if (strcmp(cmd, "build-ubuntu") == 0) return cmd_build_ubuntu(argc - 2, argv + 2);
        if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
            print_usage();
            return 0;
        }
        fprintf(stderr, "unknown subcommand: %s\n", cmd);
        print_usage();
        return 64;
    }
}
