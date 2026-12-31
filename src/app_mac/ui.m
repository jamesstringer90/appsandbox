/*
 * ui.m -- JS <-> native bridge for the macOS host.
 *
 * Speaks the same action/event protocol as the Windows WebView2 bridge
 * (see src/app_win/ui.c) so a single web/app.js drives both platforms.
 */

#import "ui.h"
#import "MainWindowController.h"
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#import "asb_core_mac.h"
#import "vz_display.h"
#import "agent_overlay.h"
#import "host_info.h"
#import "vm_dir.h"

#include "asb_types.h"
#include "asb_events.h"
#include "api_contract.h"
#include "headless.h"
#include "../core/file_transfer.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#pragma mark - Static state

static __weak WKWebView *g_webView;


static BOOL g_initialized;
static BOOL g_web_ready;
static NSMutableArray<NSDictionary *> *g_pending_messages;
static unsigned g_subscription;
static BOOL g_refresh_pending;

#pragma mark - JSON helpers

static NSString *JSONStringFromObject(id obj) {
    if (!obj) return @"null";
    NSData *data = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil];
    if (!data) return @"null";
    return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}

static NSString *escapeForJsCall(NSString *json) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:@[json] options:0 error:nil];
    NSString *literal = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    return literal;
}

void ui_post_message(NSDictionary *message) {
    if (!message) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        WKWebView *wv = g_webView;
        if (!wv) return;
        if (!g_web_ready) {
            if (!g_pending_messages) g_pending_messages = [NSMutableArray array];
            if (g_pending_messages.count < 64) [g_pending_messages addObject:message];
            return;
        }
        NSString *json = JSONStringFromObject(message);
        NSString *literal = escapeForJsCall(json);
        NSString *script = [NSString stringWithFormat:
            @"window.onHostMessage && window.onHostMessage(JSON.parse(%@[0]))", literal];
        [wv evaluateJavaScript:script completionHandler:nil];
    });
}

static AsbVmId vmIdForMessage(NSDictionary *msg);

static void showVmContextMenu(NSDictionary *message) {
    NSString *vmId = message[@"vmId"] ?: message[@"templateId"];
    NSArray *items = message[@"items"];
    NSNumber *x = message[@"x"], *y = message[@"y"];
    NSNumber *width = message[@"width"] ?: @1, *height = message[@"height"] ?: @1;
    if (![vmId isKindOfClass:NSString.class] || ![items isKindOfClass:NSArray.class] || !items.count || items.count > ASB_MAX_VMS ||
        ![x isKindOfClass:NSNumber.class] || ![y isKindOfClass:NSNumber.class] ||
        ![width isKindOfClass:NSNumber.class] || ![height isKindOfClass:NSNumber.class] ||
        width.doubleValue <= 0 || height.doubleValue <= 0) return;
    CGFloat left = x.doubleValue / width.doubleValue, top = y.doubleValue / height.doubleValue;
    if (!(left >= 0 && left <= 1 && top >= 0 && top <= 1)) return;
    NSMutableArray *actions = [NSMutableArray array];
    BOOL windowOptions = NO;
    for (NSDictionary *entry in items) {
        if (![entry isKindOfClass:NSDictionary.class] || ![entry[@"label"] isKindOfClass:NSString.class] ||
            ![entry[@"action"] isKindOfClass:NSString.class]) return;
        if ([entry[@"action"] isEqualToString:@"window-options"]) windowOptions = YES;
        else [actions addObject:entry];
    }
    AsbVmId identity = vmIdForMessage(message);
    AsbVmMac *vm = asb_mac_vm_find_by_id(identity);
    if (!vm || !g_webView.window) return;
    VzDisplayWindow *display = windowOptions && vm->running ? vm->display : nil;
    AsbViewerWindow *viewer = display.userClosed ? nil : (AsbViewerWindow *)display.window;
    if (![viewer isKindOfClass:AsbViewerWindow.class] || viewer.vmId != identity || viewer.attachedSheet) viewer = nil;
    NSRect bounds = g_webView.bounds;
    NSPoint point = NSMakePoint(NSMinX(bounds) + left * NSWidth(bounds),
        NSMinY(bounds) + (g_webView.isFlipped ? top : 1 - top) * NSHeight(bounds));
    point = [g_webView.window convertPointToScreen:[g_webView convertPoint:point toView:nil]];
    NSNumber *shortcut = message[@"shortcut"], *toolbar = message[@"toolbar"];
    if ((shortcut && ![shortcut isKindOfClass:NSNumber.class]) || (toolbar && ![toolbar isKindOfClass:NSNumber.class])) return;
    if (shortcut.integerValue && (!viewer.inGrid || !viewer.visible || !(shortcut.integerValue & ASB_VIEWER_TOOLBAR))) return;
    [AsbVmMenuPanel showInWindow:g_webView.window atPoint:point alignRight:message[@"width"] != nil && !shortcut.integerValue
                         viewer:viewer toolbar:(toolbar.unsignedIntegerValue & ASB_VIEWER_TOOLBAR) shortcut:shortcut.integerValue
                        actions:actions select:^(NSString *action) {
        ui_post_message(@{@"type":@"vmContextAction", @"vmId":vmId, @"menuAction":action});
    }];
}

#pragma mark - Event translation

static NSDictionary *buildHostInfoDict(void) {
    int vmCores = 0;
    int vmRamMb = 0;
    int vmHddGb = 0;
    int count = asb_mac_vm_count();
    for (int i = 0; i < count; i++) {
        AsbVmMac *vm = asb_mac_vm_get(i);
        if (!vm || vm->template_ready) continue;
        if (vm->running) {
            vmCores += vm->cpu_cores;
            vmRamMb += vm->ram_mb;
        }
        vmHddGb += vm->hdd_gb;
    }
    NSString *endpoint = asb_api_mcp_endpoint();
    return @{
        @"mcpOnline": @((BOOL)(endpoint.length > 0)),
        @"mcpEndpoint": endpoint,
        @"mcpDiscoveryPath": asb_api_discovery_path(),
        @"hostCores": @([HostInfo hostCores]),
        @"hostRamMb": @([HostInfo hostRamMb]),
        @"vmCores":   @(vmCores),
        @"vmRamMb":   @(vmRamMb),
        @"freeGb":    @([HostInfo freeGb]),
        @"defaultDiskDirectory": [VmDir vmsRootDirectory].path,
        @"vmHddGb":   @(vmHddGb),
        @"gpus":      asb_mac_gpu_choices(),
    };
}

static void collectVms(NSMutableArray<NSDictionary *> *outJs) {
    int count = asb_mac_vm_count();
    for (int i = 0; i < count; i++) {
        AsbVmMac *vm = asb_mac_vm_get(i);
        if (vm->template_ready) continue;
        [outJs addObject:asb_mac_vm_snapshot(vm)];
    }
}

static void sendVmListChanged(void) {
    NSMutableArray<NSDictionary *> *jsVms = [NSMutableArray array];
    collectVms(jsVms);

    ui_post_message(@{
        @"type": @"vmListChanged",
        @"vms": jsVms,
        @"hostInfo": buildHostInfoDict(),
    });
    ui_post_message(@{ @"type": @"templates", @"templates": asb_mac_templates(nil) });
}

static void sendFullState(void) {
    NSMutableArray<NSDictionary *> *jsVms = [NSMutableArray array];
    collectVms(jsVms);

    ui_post_message(@{
        @"type": @"fullState",
        @"vms": jsVms,
        @"hostInfo": buildHostInfoDict(),
        @"adapters": @[],
        @"defaultAdapter": @0,
        @"templates": asb_mac_templates(nil),
    });
}

static void sendLog(NSString *message) {
    if (!message) return;
    ui_post_message(@{ @"type": @"log", @"message": message });
}

static void sendAlert(NSString *message) {
    if (!message) return;
    ui_post_message(@{ @"type": @"alert", @"message": message });
}

#pragma mark - Orchestrator event callback

static void AsbEventCallback(const CoreVmEvent *event, void *context) {
    (void)context;
    int type = event->type;
    NSString *str = event->str_value ? @(event->str_value) : nil;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!g_initialized) return;
        switch (type) {
        case CORE_VM_EVENT_DIAG:
        case CORE_VM_EVENT_LOG: sendLog(str); return;
        case CORE_VM_EVENT_ALERT: sendAlert(str); return;
        default: break;
        }
        if (g_refresh_pending) return;
        g_refresh_pending = YES;
        dispatch_async(dispatch_get_main_queue(), ^{
            g_refresh_pending = NO;
            if (!g_initialized) return;
            sendVmListChanged();
        });
    });
}

void ui_shutdown(void) {
    g_initialized = NO;
    g_web_ready = NO;
    g_pending_messages = nil;
    asb_events_unsubscribe(g_subscription);
    asb_api_stop();
    g_webView = nil;
}

#pragma mark - Public entry points

/* Clear any leftover /tmp/appsandbox-ssh-*.command files from prior app
 * runs. They're harmless but have stale ssh ports baked in; easier to
 * nuke them than explain to a user who finds them. */
static void cleanupStaleSshScripts(void) {
    uid_t uid = [VmDir ownerUID];
    if (!uid) return;
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *tmpDir = @"/private/tmp";
    NSString *prefix = [NSString stringWithFormat:@"appsandbox-ssh-%u-", uid];
    NSArray *entries = [fm contentsOfDirectoryAtPath:tmpDir error:nil];
    for (NSString *f in entries) {
        if (![f hasPrefix:prefix] || ![f hasSuffix:@".command"]) continue;
        NSString *path = [tmpDir stringByAppendingPathComponent:f];
        struct stat st;
        if (lstat(path.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == uid)
            unlink(path.fileSystemRepresentation);
    }
}

void ui_set_webview(WKWebView *webView) {
    if (g_webView != webView) {
        g_web_ready = NO;
        g_pending_messages = nil;
    }
    g_webView = webView;
    if (g_initialized) return;
    g_initialized = YES;

    cleanupStaleSshScripts();
    asb_mac_init();
    g_subscription = asb_events_subscribe(AsbEventCallback, NULL);
    if (!asb_api_start(1)) sendAlert(@"The local API could not start. See headless.log for details.");
}

#pragma mark - Incoming action dispatch

static AsbVmId vmIdForMessage(NSDictionary *msg) {
    BOOL template_resource=msg[@"templateId"]!=nil;
    if (template_resource && msg[@"vmId"]) return 0;
    id target=msg[template_resource?@"templateId":@"vmId"];
    if (![target isKindOfClass:[NSString class]]) return 0;
    AsbVmId identity=template_resource?asb_template_id_parse([target UTF8String]):asb_vm_id_parse([target UTF8String]);
    AsbVmMac *vm=asb_mac_vm_find_by_id(identity);
    return vm && !!vm->is_template==!!template_resource?identity:0;
}

static void handleCreateVm(NSDictionary *msg) {
    NSString *name      = msg[@"name"];
    NSString *osType    = msg[@"osType"] ?: @"macOS";
    const AsbApiGuestOs *guest=asb_api_guest_os_utf8(osType.UTF8String);
    if (guest) osType=@(guest->backend_utf8);
    NSString *image     = msg[@"imagePath"];
    NSString *diskDirectory = msg[@"diskDirectory"] ?: @"";
    NSString *adminUser = msg[@"adminUser"];
    NSString *adminPass = msg[@"adminPass"];
    BOOL sshEnabled     = [msg[@"sshEnabled"] boolValue];
    BOOL sshDeployKey   = [msg[@"sshDeployKey"] boolValue];
    BOOL testMode       = [msg[@"testMode"] boolValue];
    int ramMb           = [msg[@"ramMb"] intValue];
    int hddGb           = [msg[@"hddGb"] intValue];
    int cpuCores        = [msg[@"cpuCores"] intValue];
    int gpuMode         = [msg[@"gpuMode"] intValue];
    int networkMode     = 1;
    id gpuId = msg[@"gpuId"] ?: @"";
    id gpuMemory = msg[@"gpuMemoryMb"] ?: @0;
    if (![gpuId isKindOfClass:[NSString class]] || ![gpuMemory isKindOfClass:[NSNumber class]] ||
        [gpuMemory doubleValue] != [gpuMemory intValue] || [gpuMemory intValue] < 0) {
        sendAlert(@"Invalid GPU selection or dedicated GPU memory.");
        return;
    }

    NSString *usernameError = asb_mac_validate_username(osType, adminUser, [msg[@"isTemplate"] boolValue]?nil:name);
    if (usernameError) {
        sendAlert(usernameError);
        return;
    }
    NSString *passwordError = asb_mac_validate_password(osType, adminPass);
    if (passwordError) {
        sendAlert(passwordError);
        return;
    }

    const char *imagePath = (image.length > 0) ? [image UTF8String] : NULL;
    int rc = asb_mac_vm_create([name UTF8String], [osType UTF8String],
                                ramMb, hddGb, cpuCores,
                                gpuMode, [gpuId UTF8String], [gpuMemory intValue], networkMode, imagePath,
                                diskDirectory.UTF8String,
                                [adminUser UTF8String], [adminPass UTF8String],
                                sshEnabled, sshDeployKey, testMode, [msg[@"isTemplate"] boolValue],
                                asb_template_id_parse([msg[@"templateId"] UTF8String]),
                                [msg[@"templateName"] UTF8String]);
    if (rc != 0) {
        sendAlert([NSString stringWithFormat:@"Create failed (error %d)", rc]);
    }
}

static void handleStartVm(NSDictionary *msg) {
    AsbVmId vm_id = vmIdForMessage(msg);
    if (!vm_id) return;
    asb_mac_vm_start(vm_id);
}

static void handleStopVm(NSDictionary *msg, BOOL force) {
    AsbVmId vm_id = vmIdForMessage(msg);
    if (!vm_id) return;
    BOOL transfers = asb_file_pending(vm_id);
    BOOL storage = asb_mac_usb_storage(vm_id);
    if ([msg[@"checkOnly"] boolValue] || (transfers && ![msg[@"fileTransfersConfirmed"] boolValue]) ||
        (storage && ![msg[@"usbStorageConfirmed"] boolValue])) {
        char warning[ASB_SHUTDOWN_WARNING_SIZE];
        asb_shutdown_warning(warning, transfers, storage, NO);
        ui_post_message(@{@"type":@"stopCheck", @"warning":@(warning), @"vmId":msg[@"vmId"] ?: msg[@"templateId"],
                          @"force":@(force), @"transfersPending":@(transfers), @"usbStorage":@(storage)});
        return;
    }
    asb_mac_vm_stop(vm_id, force);
}

BOOL ui_confirm_shutdown(uint64_t vm_id, BOOL force, BOOL viewer) {
    BOOL downloading = NO;
    NSMutableArray<NSString *> *inProgress = [NSMutableArray array];
    NSMutableArray<NSString *> *provisioning = [NSMutableArray array];
    if (!vm_id) {
        for (int i = 0; i < asb_mac_vm_count(); i++) {
            AsbVmMac *vm = asb_mac_vm_get(i);
            if (!vm) continue;
            if (vm->disk_built && vm->mac_provisioning_pending)
                [provisioning addObject:@(vm->name)];
            if (!vm->disk_built && vm->install_progress >= 0) {
                if (!strncmp(vm->install_status, "Download", 8)) downloading = YES;
                [inProgress addObject:@(vm->name)];
            }
        }
    }
    char warning[ASB_SHUTDOWN_WARNING_SIZE];
    asb_shutdown_warning(warning, asb_file_pending(vm_id), asb_mac_usb_storage(vm_id), downloading);
    NSMutableArray *warnings = [NSMutableArray array];
    if (*warning) [warnings addObject:@(warning)];
    if (viewer && force) [warnings addObject:@ASB_FORCE_STOP_WARNING];
    if (inProgress.count) {
        NSString *names = [inProgress componentsJoinedByString:@", "];
        [warnings addObject:[NSString stringWithFormat:downloading ? @"VM creation in progress: %@" :
            @"Quitting will interrupt creation of %@. You can delete unfinished VMs after reopening AppSandbox.", names]];
    }
    if (provisioning.count)
        [warnings addObject:[NSString stringWithFormat:
            @"Account setup has not finished for %@. Keep AppSandbox open until setup completes. "
             "If you quit now, these unfinished VMs will need to be recreated.",
            [provisioning componentsJoinedByString:@", "]]];
    if (!warnings.count) return YES;
    NSAlert *alert = [NSAlert new];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = !vm_id ? @"Quit App Sandbox and stop all VMs?" : force ? @"Force stop this VM?" : @"Shut down this VM?";
    alert.informativeText = [warnings componentsJoinedByString:@"\n\n"];
    [alert addButtonWithTitle:downloading || provisioning.count ? @"Keep AppSandbox Open" : @"Cancel"];
    [alert addButtonWithTitle:!vm_id ? @"Quit" : force ? @"Force Stop" : @"Shut Down"];
    return [alert runModal] == NSAlertSecondButtonReturn;
}

static void handleDeleteVm(NSDictionary *msg) {
    AsbVmId vm_id = vmIdForMessage(msg);
    if (!vm_id) return;
    asb_mac_vm_delete(vm_id);
}

int ui_open_display(AsbVmId vm_id) {
    MainWindowController *controller = (MainWindowController *)g_webView.window.windowController;
    if (!controller.viewerGrid) return asb_mac_open_display(vm_id);
    AsbVmMac *vm = asb_mac_vm_find_by_id(vm_id);
    if (!vm || vm->is_template) return BACKEND_ERR_NOT_FOUND;
    if (!vm->running) return BACKEND_ERR_NOT_RUNNING;
    [controller focusGridViewer:vm_id];
    return BACKEND_OK;
}

static void handleConnectDisplay(NSDictionary *msg) {
    AsbVmId vm_id = vmIdForMessage(msg);
    if (!vm_id) return;
    int rc = ui_open_display(vm_id);
    if (rc != BACKEND_OK) sendAlert(@"The VM display is not ready yet. Wait for the guest to finish starting.");
}

static void sendVmEditResult(NSNumber *requestId, NSString *error) {
    sendVmListChanged();
    ui_post_message(@{@"type": @"vmEditResult", @"requestId": requestId, @"error": error ?: @""});
}

static void handleEditVm(NSDictionary *msg) {
    AsbVmId vm_id = msg[@"templateId"] ? 0 : vmIdForMessage(msg);
    NSString *field = msg[@"field"];
    id rawValue = msg[@"value"];
    NSNumber *requestId = [msg[@"requestId"] isKindOfClass:[NSNumber class]] ? msg[@"requestId"] : @0;
    NSString *updateError = @"VM configuration could not be updated.";
    if (!vm_id || ![field isKindOfClass:[NSString class]] ||
        (![rawValue isKindOfClass:[NSString class]] && ![rawValue isKindOfClass:[NSNumber class]])) {
        sendVmEditResult(requestId, updateError);
        return;
    }
    NSString *value = [rawValue isKindOfClass:[NSString class]]
        ? rawValue : [NSString stringWithFormat:@"%@", rawValue];
    if ([field isEqualToString:@"hddGb"]) {
        asb_mac_vm_set_disk_size(vm_id, value.UTF8String, ^(int rc, NSString *detail) {
            sendVmEditResult(requestId, rc == BACKEND_OK ? nil : (detail ?: updateError));
        });
        return;
    }
    AsbVmMac *vm = asb_mac_vm_find_by_id(vm_id);
    if (vm && (vm->running || (!vm->disk_built && vm->install_progress >= 0)))
        updateError = @"VM settings can only be changed when the VM is stopped and its disk build has finished.";
    else if (vm) {
        if ([field isEqualToString:@"gpuMode"] && msg[@"gpuId"]) {
            id gpuId = msg[@"gpuId"], memory = msg[@"gpuMemoryMb"] ?: @0;
            if ([gpuId isKindOfClass:NSString.class] && [memory isKindOfClass:NSNumber.class] &&
                [memory doubleValue] == [memory intValue] && [memory intValue] >= 0) {
                updateError = asb_mac_validate_gpu_selection(@(vm->os_type), value.intValue, gpuId,
                    [memory intValue], vm->ram_mb, vm->is_template);
                if (!updateError && asb_mac_vm_set_gpu(vm_id, value.intValue, gpuId, [memory intValue]) != BACKEND_OK)
                    updateError = @"VM GPU configuration could not be updated.";
            }
            sendVmEditResult(requestId, updateError);
            return;
        }
        NSString *gpuError = [field isEqualToString:@"gpuMemoryMb"] ?
            asb_mac_validate_gpu_memory_edit(vm, value.intValue) : nil;
        NSString *ramError = [field isEqualToString:@"ramMb"] ?
            asb_mac_validate_ram(@(vm->os_type), value.intValue) : nil;
        if (gpuError || ramError) updateError = gpuError ?: ramError;
        else if (asb_mac_vm_edit(vm_id, field.UTF8String, value.UTF8String) == BACKEND_OK)
            updateError = nil;
    }
    sendVmEditResult(requestId, updateError);
}

static void handleBrowseImage(NSDictionary *msg) {
    (void)msg;
    dispatch_async(dispatch_get_main_queue(), ^{
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = NO;
        panel.allowsMultipleSelection = NO;
        NSMutableArray<UTType *> *types = [NSMutableArray array];
        UTType *iso  = [UTType typeWithFilenameExtension:@"iso"];
        UTType *esd = [UTType typeWithFilenameExtension:@"esd"];
        if (esd)  [types addObject:esd];
        if (iso)  [types addObject:iso];
        panel.allowedContentTypes = types;
        panel.message = @"Select an ISO or Windows ESD";
        [panel beginWithCompletionHandler:^(NSModalResponse result) {
            NSString *path = @"";
            if (result == NSModalResponseOK && panel.URL) path = panel.URL.path;
            ui_post_message(@{ @"type": @"browseResult", @"path": path });
        }];
    });
}

static void handleBrowseDiskDirectory(NSDictionary *msg) {
    NSString *initial = [msg[@"path"] isKindOfClass:[NSString class]] ? msg[@"path"] : @"";
    dispatch_async(dispatch_get_main_queue(), ^{
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseFiles = NO;
        panel.canChooseDirectories = YES;
        panel.canCreateDirectories = YES;
        panel.allowsMultipleSelection = NO;
        panel.message = @"Choose a folder for this VM's disks";
        panel.directoryURL = initial.length ? [NSURL fileURLWithPath:initial isDirectory:YES]
                                            : [VmDir vmsRootDirectory];
        [panel beginWithCompletionHandler:^(NSModalResponse result) {
            NSString *path = result == NSModalResponseOK && panel.URL ? panel.URL.path : @"";
            ui_post_message(@{ @"type": @"diskDirectoryBrowseResult", @"path": path });
        }];
    });
}

static void handleGetDiskSpace(NSDictionary *msg) {
    BOOL validPath = !msg[@"path"] || [msg[@"path"] isKindOfClass:[NSString class]];
    NSString *path = validPath ? (msg[@"path"] ?: @"") : @"";
    NSNumber *requestId = [msg[@"requestId"] isKindOfClass:[NSNumber class]] ? msg[@"requestId"] : @0;
    /* Filesystem queries can block on external/network volumes. Echo the
     * request so the UI can discard a reply after the user chooses another path. */
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int freeGb = validPath ? [HostInfo freeGbForDirectory:path] : -1;
        ui_post_message(@{ @"type": @"diskSpace", @"path": path,
                    @"cachedImages": [HostInfo cachedImages],
                    @"requestId": requestId, @"freeGb": @(freeGb) });
    });
}

void ui_handle_message(NSString *json) {
    if (json.length == 0) return;
    NSData *data = [json dataUsingEncoding:NSUTF8StringEncoding];
    NSError *err = nil;
    id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:&err];
    if (![parsed isKindOfClass:[NSDictionary class]]) {
        NSLog(@"[ui] invalid message: %@", json);
        return;
    }
    NSDictionary *msg = parsed;
    NSString *action = msg[@"action"];
    if (action.length == 0) return;

    if ([action isEqualToString:@"uiReady"] || [action isEqualToString:@"getState"]) {
        if ([action isEqualToString:@"uiReady"]) {
            g_web_ready = YES;
            NSArray<NSDictionary *> *pending = g_pending_messages;
            g_pending_messages = nil;
            for (NSDictionary *message in pending) ui_post_message(message);
        }
        sendFullState();
    } else if ([action isEqualToString:@"gridMonitors"]) {
        MainWindowController *controller = (MainWindowController *)g_webView.window.windowController;
        ui_post_message(@{@"type": @"gridMonitors", @"monitors": [controller hostMonitors]});
    } else if ([action isEqualToString:@"gridLaunch"]) {
        MainWindowController *controller = (MainWindowController *)g_webView.window.windowController;
        NSScreen *screen = [controller screenForMonitorId:msg[@"monitorId"]];
        if (msg[@"monitorId"] && !screen) sendAlert(@"Display unavailable. Reopen Swarm Manager to refresh the list.");
        else if (![controller showGridOnScreen:screen expandedVmId:nil]) sendAlert(@"Cannot open Swarm Manager during a window transition.");
    } else if ([action isEqualToString:@"gridFullscreen"]) {
        [(MainWindowController *)g_webView.window.windowController toggleGridFullscreen];
    } else if ([action isEqualToString:@"viewerGrid"]) {
        [(MainWindowController *)g_webView.window.windowController setViewerGrid:msg];
    } else if ([action isEqualToString:@"setMinSize"]) {
        MainWindowController *controller = (MainWindowController *)g_webView.window.windowController;
        if ([msg[@"rowsHeight"] isKindOfClass:NSNumber.class]) {
            CGFloat maximum = [msg[@"maxRowsHeight"] isKindOfClass:NSNumber.class] ? [msg[@"maxRowsHeight"] doubleValue] : 0;
            [controller setRowsHeight:[msg[@"rowsHeight"] doubleValue] maximum:maximum];
        }
        if ([msg[@"dialogHeight"] isKindOfClass:NSNumber.class])
            [controller setDialogHeight:[msg[@"dialogHeight"] doubleValue]];
    } else if ([action isEqualToString:@"createVm"]) {
        handleCreateVm(msg);
    } else if ([action isEqualToString:@"startVm"]) {
        handleStartVm(msg);
    } else if ([action isEqualToString:@"stopVm"] || [action isEqualToString:@"shutdownVm"]) {
        handleStopVm(msg, [action isEqualToString:@"stopVm"]);
    } else if ([action isEqualToString:@"deleteVm"]) {
        handleDeleteVm(msg);
    } else if ([action isEqualToString:@"connectIddVm"]) {
        handleConnectDisplay(msg);
    } else if ([action isEqualToString:@"editVm"]) {
        handleEditVm(msg);
    } else if ([action isEqualToString:@"browseImage"]) {
        handleBrowseImage(msg);
    } else if ([action isEqualToString:@"browseDiskDirectory"]) {
        handleBrowseDiskDirectory(msg);
    } else if ([action isEqualToString:@"getDiskSpace"]) {
        handleGetDiskSpace(msg);
    } else if ([action isEqualToString:@"log"]) {
        NSString *message = msg[@"message"];
        if (message) sendLog(message);
    } else if ([action isEqualToString:@"vmContextMenu"]) {
        showVmContextMenu(msg);
    } else if ([action isEqualToString:@"sshConnect"]) {
        AsbVmId vm_id = vmIdForMessage(msg);
        if (!vm_id) return;
        AsbVmMac *vm = asb_mac_vm_find_by_id(vm_id);
        if (!vm) { sendLog(@"SSH: vm not found"); return; }
        if (vm->ssh_port <= 0) {
            sendLog([NSString stringWithFormat:
                @"SSH: proxy not bound yet (ssh_state=%d)", vm->ssh_state]);
            return;
        }

        uid_t uid = [VmDir ownerUID];
        gid_t gid = [VmDir ownerGID];
        if (!uid) {
            sendLog(@"SSH: no desktop user available for Terminal");
            return;
        }
        NSString *user = [NSString stringWithUTF8String:
            vm->admin_user[0] ? vm->admin_user : "user"];
        NSString *quotedUser = [NSString stringWithFormat:@"'%@'",
            [user stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"]];
        NSString *keyopt = @"";
        if (vm->ssh_deploy_key) {
            NSString *keyPath = asb_mac_ssh_key_path();
            keyopt = [NSString stringWithFormat:
                @"-i '%@' -o IdentitiesOnly=yes -o StrictHostKeyChecking=no "
                @"-o \"UserKnownHostsFile=$(/usr/bin/getconf DARWIN_USER_TEMP_DIR)appsandbox_known_hosts\" ",
                [keyPath stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"]];
        }
        /* \033c full-reset clears Terminal's "Last login" banner and the
         * auto-echoed path it types before running a .command. */
        NSString *body = [NSString stringWithFormat:
            @"#!/bin/sh\n"
            @"/bin/rm -f -- \"$0\"\n"
            @"printf '\\033c'\n"
            @"exec /usr/bin/ssh %@-l %@ -p %d 127.0.0.1\n",
            keyopt, quotedUser, vm->ssh_port];
        char path[128];
        snprintf(path, sizeof(path), "/private/tmp/appsandbox-ssh-%u-XXXXXX.command", uid);
        int fd = mkstemps(path, (int)strlen(".command"));
        if (fd < 0) {
            sendLog([NSString stringWithFormat:@"SSH: temp script creation failed: %s", strerror(errno)]);
            return;
        }
        NSString *tmp = @(path);
        NSFileHandle *file = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:NO];
        NSError *wErr = nil;
        BOOL written = [file writeData:[body dataUsingEncoding:NSUTF8StringEncoding] error:&wErr];
        BOOL ready = written && fchmod(fd, 0700) == 0 && fchown(fd, uid, gid) == 0;
        int error = errno;
        if (close(fd) != 0 && ready) { ready = NO; error = errno; }
        if (!ready) {
            unlink(path);
            sendLog([NSString stringWithFormat:@"SSH: temp script preparation failed: %@",
                     wErr.localizedDescription ?: @(strerror(error))]);
            return;
        }

        NSTask *t = [[NSTask alloc] init];
        t.launchPath = @"/bin/launchctl";
        MainWindowController *controller = (MainWindowController *)g_webView.window.windowController;
        BOOL windowedGrid = controller.viewerGrid && !(g_webView.window.styleMask & NSWindowStyleMaskFullScreen);
        t.arguments = @[@"asuser", [NSString stringWithFormat:@"%u", uid], @"/usr/bin/sudo", @"-n", @"-H",
                        @"-u", [NSString stringWithFormat:@"#%u", uid], @"--", @"/usr/bin/open",
                        windowedGrid ? @"-na" : @"-a", @"Terminal", tmp];
        NSString *success = [NSString stringWithFormat:@"SSH: opened Terminal (127.0.0.1:%d as %@)", vm->ssh_port, user];
        t.terminationHandler = ^(NSTask *task) {
            if (task.terminationStatus == 0) sendLog(success);
            else {
                unlink(tmp.fileSystemRepresentation);
                sendLog([NSString stringWithFormat:@"SSH: open Terminal failed (exit %d)", task.terminationStatus]);
            }
        };
        NSError *runErr = nil;
        if (![t launchAndReturnError:&runErr]) {
            unlink(path);
            sendLog([NSString stringWithFormat:@"SSH: open Terminal failed: %@",
                     runErr.localizedDescription]);
            return;
        }
    } else if ([action isEqualToString:@"deleteTemplate"]) {
        AsbVmMac *vm = asb_mac_vm_find_by_id(asb_template_id_parse([msg[@"templateId"] UTF8String]));
        if (!vm || !vm->is_template || asb_mac_template_delete(vm->unique_id) != BACKEND_OK)
            sendAlert(@"Template could not be deleted.");
    } else if ([action isEqualToString:@"snapTake"] ||
               [action isEqualToString:@"snapDelete"] ||
               [action isEqualToString:@"snapDeleteBranch"] ||
               [action isEqualToString:@"snapRename"] ||
               [action isEqualToString:@"enableFeature"] ||
               [action isEqualToString:@"enableFeatureReboot"]) {
        sendLog([NSString stringWithFormat:@"%@ is not supported on macOS yet.", action]);
    } else {
        NSLog(@"[ui] unhandled action: %@", action);
    }
}
