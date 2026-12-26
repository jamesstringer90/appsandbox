#import "AppDelegate.h"
#import "MainWindowController.h"
#import "asb_core_mac.h"
#import "agent_overlay.h"
#import "ui.h"
#include "asb_types.h"
#include "asb_events.h"

typedef NS_ENUM(NSInteger, VmMenuAction) {
    VmMenuStart = 1,
    VmMenuConnect,
    VmMenuShutdown,
    VmMenuForceStop,
};

@interface AppDelegate () <NSMenuDelegate, NSMenuItemValidation>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, weak) NSMenuItem *statusGridItem;
@property (nonatomic, strong) NSMenuItem *viewerMenuItem;
@property (nonatomic, weak) AsbViewerWindow *viewerMenuWindow;
@property (nonatomic) BOOL statusMenuOpen;
@property (nonatomic) NSInteger statusVmStart;
@property (nonatomic, strong) id statusMouseMonitor;
@property (nonatomic, strong) id statusActivationObserver;
@property (nonatomic) unsigned statusSubscription;
- (void)refreshStatusMenu;
@end

static __weak AppDelegate *statusMenuDelegate;

static void statusCoreEvent(const CoreVmEvent *event, void *context) {
    (void)context;
    switch (event->type) {
        case CORE_VM_EVENT_LIST_CHANGED:
        case CORE_VM_EVENT_STATE_CHANGED:
        case CORE_VM_EVENT_AGENT_STATUS:
        case CORE_VM_EVENT_PROGRESS:
        case CORE_VM_EVENT_INSTALL_STATUS: break;
        default: return;
    }
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        AppDelegate *delegate = statusMenuDelegate;
        if (delegate.statusMenuOpen) [delegate refreshStatusMenu];
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

static NSImage *menuBarLogo(void) {
    NSImage *icon = NSApp.applicationIconImage;
    NSRect proposed = NSMakeRect(0, 0, 1024, 1024);
    CGImageRef source = [icon CGImageForProposedRect:&proposed context:nil hints:nil];
    NSBitmapImageRep *bitmap = source ? [[NSBitmapImageRep alloc] initWithCGImage:source] : nil;
    NSInteger width = bitmap.pixelsWide, height = bitmap.pixelsHigh;
    NSInteger left = width, top = height, right = -1, bottom = -1;
    if (bitmap.hasAlpha && bitmap.samplesPerPixel <= 16) {
        NSInteger alpha = (bitmap.bitmapFormat & NSBitmapFormatAlphaFirst) ? 0 : bitmap.samplesPerPixel - 1;
        NSUInteger pixel[16];
        for (NSInteger y = 0; y < height; ++y) {
            for (NSInteger x = 0; x < width; ++x) {
                [bitmap getPixel:pixel atX:x y:y];
                if (!pixel[alpha]) continue;
                left = MIN(left, x); right = MAX(right, x);
                top = MIN(top, y); bottom = MAX(bottom, y);
            }
        }
    }
    NSImage *image;
    if (right >= left && bottom >= top) {
        CGRect bounds = CGRectMake(left, top, right - left + 1, bottom - top + 1);
        CGImageRef cropped = CGImageCreateWithImageInRect(bitmap.CGImage, bounds);
        image = [[NSImage alloc] initWithCGImage:cropped
                                         size:NSMakeSize(18.0 * bounds.size.width / bounds.size.height, 18)];
        CGImageRelease(cropped);
    } else {
        image = [icon copy];
        image.size = NSMakeSize(18, 18);
    }
    image.template = NO;
    return image;
}

@implementation AppDelegate

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;

    if (!self.headlessQuitHandler) {
        self.mainWindowController = [[MainWindowController alloc] init];
        [self.mainWindowController showWindow:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [self installMenuItems];
    }
    @try {
        [self installStatusItem];
    } @catch (NSException *exception) {
        NSLog(@"AppSandbox menu bar unavailable: %@", exception.reason);
    }
}

- (void)installStatusItem {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    if (!self.statusItem) return;
    self.statusItem.button.image = menuBarLogo();
    self.statusItem.button.toolTip = @"AppSandbox";
    [self.statusItem.button setAccessibilityLabel:@"AppSandbox"];
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"AppSandbox"];
    menu.delegate = self;
    menu.autoenablesItems = NO;
    NSMenuItem *show = [menu addItemWithTitle:self.headlessQuitHandler ? NSLocalizedString(@"Headless API", @"") : NSLocalizedString(@"Show AppSandbox", @"")
                                     action:self.headlessQuitHandler ? NULL : @selector(showMainWindow:)
                              keyEquivalent:@""];
    show.target = self;
    show.enabled = !self.headlessQuitHandler;
    self.statusVmStart = [self addVmSectionToMenu:menu];
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *quit = [menu addItemWithTitle:NSLocalizedString(@"Quit AppSandbox", @"") action:@selector(terminate:) keyEquivalent:@""];
    quit.target = NSApp;
    self.statusItem.menu = menu;
    statusMenuDelegate = self;
    self.statusSubscription = asb_events_subscribe(statusCoreEvent, NULL);
}

- (void)menuWillOpen:(NSMenu *)menu {
    if (menu != self.statusItem.menu || self.statusMenuOpen) return;
    self.statusMenuOpen = YES;
    __weak AppDelegate *weakSelf = self;
    self.statusMouseMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:
        NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown
        handler:^(NSEvent *event) {
            (void)event;
            [weakSelf.statusItem.menu cancelTrackingWithoutAnimation];
        }];
    self.statusActivationObserver = [[[NSWorkspace sharedWorkspace] notificationCenter]
        addObserverForName:NSWorkspaceDidActivateApplicationNotification object:nil queue:nil
        usingBlock:^(NSNotification *notification) {
            NSRunningApplication *app = notification.userInfo[NSWorkspaceApplicationKey];
            if (app.processIdentifier != NSProcessInfo.processInfo.processIdentifier)
                [weakSelf.statusItem.menu cancelTrackingWithoutAnimation];
        }];
}

- (void)stopStatusMenuTracking {
    self.statusMenuOpen = NO;
    if (self.statusMouseMonitor) [NSEvent removeMonitor:self.statusMouseMonitor];
    self.statusMouseMonitor = nil;
    if (self.statusActivationObserver)
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self.statusActivationObserver];
    self.statusActivationObserver = nil;
}

- (void)menuDidClose:(NSMenu *)menu {
    if (menu == self.statusItem.menu) [self stopStatusMenuTracking];
}

- (void)applicationDidResignActive:(NSNotification *)notification {
    (void)notification;
    if (self.statusMenuOpen) [self.statusItem.menu cancelTrackingWithoutAnimation];
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    if (menu == self.viewerMenuItem.submenu) {
        AsbViewerWindow *viewer = self.viewerMenuWindow;
        if (viewer) [viewer populateViewerMenu:menu];
        else [menu removeAllItems];
        return;
    }
    if (menu != self.statusItem.menu) return;
    if (self.statusGridItem) self.statusGridItem.submenu = [self gridLaunchMenu];
    [self refreshStatusMenu];
}

- (void)launchGrid:(NSMenuItem *)sender {
    NSScreen *screen = [self.mainWindowController screenForMonitorId:sender.representedObject];
    if (sender.representedObject && !screen) return;
    [self.mainWindowController showGridOnScreen:screen expandedVmId:nil];
}

- (NSMenu *)gridLaunchMenu {
    NSMenu *menu = [[NSMenu alloc] initWithTitle:NSLocalizedString(@"Launch Swarm Manager", @"")];
    NSMenuItem *windowed = [menu addItemWithTitle:NSLocalizedString(@"Windowed", @"") action:@selector(launchGrid:) keyEquivalent:@""];
    windowed.target = self;
    [menu addItem:NSMenuItem.separatorItem];
    NSArray *monitors = [self.mainWindowController hostMonitors];
    for (NSUInteger i = 0; i < monitors.count; i++) {
        NSDictionary *monitor = monitors[i];
        NSString *title = [NSLocalizedString(@"Full Screen on ", @"") stringByAppendingString:monitor[@"name"]];
        if (monitors.count > 1) title = [title stringByAppendingFormat:NSLocalizedString(@" (Display %lu)", @""), (unsigned long)i + 1];
        NSMenuItem *item = [menu addItemWithTitle:title action:@selector(launchGrid:) keyEquivalent:@""];
        item.representedObject = monitor[@"id"];
        if ([monitor[@"gridFullscreen"] boolValue]) item.state = NSControlStateValueOn;
        item.target = self;
    }
    return menu;
}

- (NSInteger)addVmSectionToMenu:(NSMenu *)menu {
    if (self.mainWindowController) {
        NSMenuItem *grid = [menu addItemWithTitle:NSLocalizedString(@"Launch Swarm Manager", @"") action:nil keyEquivalent:@""];
        if (menu.delegate == self) self.statusGridItem = grid;
        else grid.submenu = [self gridLaunchMenu];
    }
    if (menu.numberOfItems) [menu addItem:[NSMenuItem separatorItem]];
    NSInteger position = menu.numberOfItems;
    NSMenuItem *empty = [menu addItemWithTitle:NSLocalizedString(@"No sandboxes", @"") action:nil keyEquivalent:@""];
    empty.enabled = NO;
    empty.tag = -1;
    return position;
}

- (NSMenu *)applicationDockMenu:(NSApplication *)sender {
    (void)sender;
    NSMenu *menu = [[NSMenu alloc] initWithTitle:NSLocalizedString(@"Sandboxes", @"")];
    menu.autoenablesItems = NO;
    [self updateVmItems:menu startingAt:[self addVmSectionToMenu:menu]];
    return menu;
}

- (void)refreshStatusMenu {
    if (self.statusItem.menu) [self updateVmItems:self.statusItem.menu startingAt:self.statusVmStart];
}

- (void)updateVmItems:(NSMenu *)menu startingAt:(NSInteger)position {
    NSMutableDictionary<NSNumber *, NSMenuItem *> *entries = [NSMutableDictionary dictionary];
    for (NSMenuItem *item in menu.itemArray)
        if (item.representedObject) entries[item.representedObject] = item;

    int count = 0;
    for (int i = 0; i < asb_mac_vm_count(); ++i) {
        AsbVmMac *vm = asb_mac_vm_get(i);
        if (!vm || vm->template_ready) continue;
        count++;
        NSString *state = asb_mac_vm_is_building(vm) ? NSLocalizedString(@"Building", @"")
                         : vm->starting ? NSLocalizedString(@"Starting", @"")
                         : !vm->running ? NSLocalizedString(@"Stopped", @"")
                         : vm->shutting_down ? NSLocalizedString(@"Shutting down", @"")
                         : !vm->install_complete ? NSLocalizedString(@"Installing", @"")
                         : !vm->agent_online ? NSLocalizedString(@"Booting", @"")
                         : NSLocalizedString(@"Running", @"");
        NSNumber *vmId = @(vm->unique_id);
        NSMenuItem *entry = entries[vmId];
        if (!entry) {
            entry = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
            entry.representedObject = vmId;
            NSMenu *actions = [[NSMenu alloc] initWithTitle:@(vm->name)];
            actions.autoenablesItems = NO;
            entry.submenu = actions;
            NSArray<NSString *> *titles = @[NSLocalizedString(@"Start", @""), NSLocalizedString(@"Connect", @""),
                NSLocalizedString(@"Shutdown", @""), NSLocalizedString(@"Force Stop", @"")];
            for (NSInteger action = VmMenuStart; action <= VmMenuForceStop; ++action) {
                NSMenuItem *item = [actions addItemWithTitle:titles[action - 1]
                                                    action:@selector(performVmMenuAction:)
                                             keyEquivalent:@""];
                item.target = self;
                item.tag = action;
                item.representedObject = vmId;
            }
        }
        [entries removeObjectForKey:vmId];
        if ([menu indexOfItem:entry] != position) {
            if (entry.menu == menu) [menu removeItem:entry];
            [menu insertItem:entry atIndex:position];
        }
        position++;
        entry.title = [NSString stringWithFormat:@"%s — %@", vm->name, state];
        entry.submenu.title = @(vm->name);
        for (NSMenuItem *item in entry.submenu.itemArray) {
            item.hidden = item.tag == VmMenuStart ? (vm->running || vm->starting) : (!vm->running && !vm->starting);
            item.enabled = [self validateMenuItem:item];
        }
    }
    for (NSMenuItem *removed in entries.allValues) [menu removeItem:removed];
    [menu itemWithTag:-1].hidden = count != 0;
}

- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if (item.action != @selector(performVmMenuAction:)) return YES;
    AsbVmMac *vm = asb_mac_vm_find_by_id([item.representedObject unsignedLongLongValue]);
    if (!vm) return NO;
    switch (item.tag) {
        case VmMenuStart: return vm->disk_built && !vm->template_ready && !vm->running && !vm->starting;
        case VmMenuConnect:
            return !vm->is_template && vm->running && !vm->shutting_down && vm->agent_online &&
                   (strcasecmp(vm->os_type, "Windows") != 0 || vm->idd_ready);
        case VmMenuShutdown: return vm->running && !vm->shutting_down;
        case VmMenuForceStop: return vm->running || vm->starting;
        default: return NO;
    }
}

- (void)performVmMenuAction:(NSMenuItem *)item {
    if (![self validateMenuItem:item]) return;
    AsbVmId vm_id = [item.representedObject unsignedLongLongValue];
    int rc = BACKEND_OK;
    switch (item.tag) {
        case VmMenuStart: rc = asb_mac_vm_start(vm_id); break;
        case VmMenuConnect: rc = ui_open_display(vm_id); break;
        case VmMenuShutdown: rc = asb_mac_vm_stop(vm_id, 0); break;
        case VmMenuForceStop:
            if (!ui_confirm_transfer_shutdown(vm_id)) return;
            rc = asb_mac_vm_stop(vm_id, 1); break;
    }
    if (rc != BACKEND_OK && rc != BACKEND_ERR_NOT_FOUND && rc != BACKEND_ERR_NOT_RUNNING) {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = NSLocalizedString(@"The VM action could not complete.", @"");
        alert.informativeText = self.headlessQuitHandler
            ? NSLocalizedString(@"Check the local API or headless.log for the VM's current state.", @"")
            : NSLocalizedString(@"Open AppSandbox to check the VM's current state.", @"");
        [alert runModal];
    }
}

- (void)showMainWindow:(id)sender {
    (void)sender;
    NSWindow *window = self.mainWindowController.window;
    if (window.isMiniaturized) [window deminiaturize:nil];
    [self.mainWindowController showWindow:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)visible {
    (void)sender; (void)visible;
    if (self.headlessQuitHandler) return NO;
    [self showMainWindow:nil];
    return YES;
}

- (void)updateViewerMenuForWindow:(NSWindow *)window {
    AsbViewerWindow *viewer = [window isKindOfClass:AsbViewerWindow.class] ? (AsbViewerWindow *)window : nil;
    self.viewerMenuWindow = viewer;
    self.viewerMenuItem.title = viewer.vmName ?: @"";
    self.viewerMenuItem.submenu.title = self.viewerMenuItem.title;
    self.viewerMenuItem.hidden = !viewer.vmName.length;
    if (viewer) [viewer populateViewerMenu:self.viewerMenuItem.submenu];
}

- (void)viewerMenuFocusChanged:(NSNotification *)notification {
    if ([notification.name isEqualToString:NSWindowDidBecomeKeyNotification])
        [self updateViewerMenuForWindow:notification.object];
    else if (notification.object == self.viewerMenuWindow)
        [self updateViewerMenuForWindow:NSApp.keyWindow == notification.object ? nil : NSApp.keyWindow];
}

- (void)installMenuItems {
    NSMenu *mainMenu = [NSApp mainMenu];
    if (!mainMenu) mainMenu = [[NSMenu alloc] init];
    NSMenuItem *appItem = mainMenu.numberOfItems ? [mainMenu itemAtIndex:0] : nil;
    if (!appItem) {
        appItem = [[NSMenuItem alloc] initWithTitle:@"AppSandbox" action:nil keyEquivalent:@""];
        [mainMenu addItem:appItem];
    }
    NSMenu *appMenu = appItem.submenu ?: [[NSMenu alloc] initWithTitle:@"AppSandbox"];
    appItem.submenu = appMenu;
    NSMenuItem *quit = nil;
    for (NSMenuItem *item in appMenu.itemArray)
        if (item.action == @selector(terminate:)) { quit = item; break; }
    if (!quit) quit = [appMenu addItemWithTitle:NSLocalizedString(@"Quit AppSandbox", @"")
                                        action:@selector(terminate:) keyEquivalent:@"q"];
    quit.target = NSApp;
    quit.keyEquivalent = @"q";
    quit.keyEquivalentModifierMask = NSEventModifierFlagCommand;

    NSMenu *viewerMenu = [[NSMenu alloc] initWithTitle:@""];
    viewerMenu.delegate = self;
    viewerMenu.autoenablesItems = NO;
    self.viewerMenuItem = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
    self.viewerMenuItem.submenu = viewerMenu;
    [mainMenu addItem:self.viewerMenuItem];
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    for (NSNotificationName name in @[NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification,
                                      NSWindowWillCloseNotification])
        [center addObserver:self selector:@selector(viewerMenuFocusChanged:) name:name object:nil];
    [self updateViewerMenuForWindow:NSApp.keyWindow];
    [NSApp setMainMenu:mainMenu];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return NO;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    (void)sender;

    BOOL downloading = NO;
    NSMutableArray<NSString *> *inProgress = [NSMutableArray array];
    NSMutableArray<NSString *> *provisioning = [NSMutableArray array];
    int count = asb_mac_vm_count();
    for (int i = 0; i < count; i++) {
        AsbVmMac *vm = asb_mac_vm_get(i);
        if (!vm) continue;
        if (vm->disk_built && vm->mac_provisioning_pending)
            [provisioning addObject:[NSString stringWithUTF8String:vm->name]];
        if (!vm->disk_built && vm->install_progress >= 0) {
            if (!strncmp(vm->install_status, "Download", 8)) downloading = YES;
            [inProgress addObject:[NSString stringWithUTF8String:vm->name]];
        }
    }
    if (provisioning.count) {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleWarning;
        alert.messageText = NSLocalizedString(@"Quit during macOS setup?", @"");
        alert.informativeText = [NSString stringWithFormat:
            NSLocalizedString(@"Account setup has not finished for %@. Keep AppSandbox open until setup completes. If you quit now, these unfinished VMs will need to be recreated.", @""),
            [provisioning componentsJoinedByString:@", "]];
        [alert addButtonWithTitle:NSLocalizedString(@"Keep AppSandbox Open", @"")];
        [alert addButtonWithTitle:NSLocalizedString(@"Quit", @"")];
        if ([alert runModal] != NSAlertSecondButtonReturn) return NSTerminateCancel;
    }
    if (inProgress.count == 0) {
        if (self.headlessQuitHandler) self.headlessQuitHandler();
        return NSTerminateNow;
    }

    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = downloading ? NSLocalizedString(@"Quit during an OS image download?", @"")
        : inProgress.count == 1 ? NSLocalizedString(@"Quit while creating a VM?", @"")
        : NSLocalizedString(@"Quit while creating VMs?", @"");
    NSString *names = [inProgress componentsJoinedByString:@", "];
    NSString *listNoun = inProgress.count == 1 ? NSLocalizedString(@"VM is", @"") : NSLocalizedString(@"VMs are", @"");
    alert.informativeText = [NSString stringWithFormat:
        NSLocalizedString(@"The following %@ still being created: %@.\n\nQuitting will interrupt creation. You can delete unfinished VMs after reopening AppSandbox.", @""),
        listNoun, names];
    if (downloading) {
        alert.informativeText = [NSString stringWithFormat:
            NSLocalizedString(@"Quitting will interrupt creation of %@. When you recreate the VM, AppSandbox can resume the download if the same image is available.", @""), names];
        [alert addButtonWithTitle:NSLocalizedString(@"Keep AppSandbox Open", @"")];
    }
    [alert addButtonWithTitle:NSLocalizedString(@"Quit", @"")];
    if (!downloading) [alert addButtonWithTitle:NSLocalizedString(@"Cancel", @"")];

    NSModalResponse resp = [alert runModal];
    if (resp != (downloading ? NSAlertSecondButtonReturn : NSAlertFirstButtonReturn)) return NSTerminateCancel;

    if (self.headlessQuitHandler) self.headlessQuitHandler();
    return NSTerminateNow;
}

/* Fires after applicationShouldTerminate: returns NSTerminateNow, on the main
 * thread, just before exit. A running VZ guest dies on its own when its
 * in-process VZVirtualMachine is released at process teardown, but a Windows
 * guest's QEMU is an external child that would otherwise orphan (and keep the
 * instance lock). asb_mac_cleanup stops QEMU + the channel helpers so every VM
 * dies with the app, matching the macOS-guest behavior. */
- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    asb_events_unsubscribe(self.statusSubscription);
    statusMenuDelegate = nil;
    [self stopStatusMenuTracking];
    [[NSStatusBar systemStatusBar] removeStatusItem:self.statusItem];
    self.statusItem = nil;
    ui_shutdown();
    asb_mac_cleanup();
}

@end
