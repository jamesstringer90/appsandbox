#import <AVFoundation/AVFoundation.h>
#import "agent_overlay.h"
#import "asb_core_mac.h"
#import "usb_device.h"
#import "vm_audio.h"
#import "vm_dir.h"
#import "file_explorer.h"
#import <WebKit/WebKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Carbon/Carbon.h>
#include "headless_vm.h"
#include "api_operations.h"
#include "usb_transfer.h"
#include "../core/file_transfer.h"
#include "asb_events.h"
#include <math.h>

NSString *const AsbAgentOverlayLayerName=@"AppSandbox agent overlay";

@interface AsbOverlayWebView:WKWebView
@end
@implementation AsbOverlayWebView
- (NSView *)hitTest:(NSPoint)point { (void)point;return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
- (BOOL)becomeFirstResponder { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event;return NO; }
- (BOOL)performKeyEquivalent:(NSEvent *)event { (void)event;return NO; }
- (BOOL)canBecomeKeyView { return NO; }
- (NSTextInputContext *)inputContext { return nil; }
- (void)addTrackingArea:(NSTrackingArea *)area { (void)area; }
- (void)removeTrackingArea:(NSTrackingArea *)area { (void)area; }
- (void)addGestureRecognizer:(NSGestureRecognizer *)recognizer { (void)recognizer; }
- (void)removeGestureRecognizer:(NSGestureRecognizer *)recognizer { (void)recognizer; }
- (void)setGestureRecognizers:(NSArray<NSGestureRecognizer *> *)recognizers { (void)recognizers;[super setGestureRecognizers:@[]]; }
- (void)registerForDraggedTypes:(NSArray<NSPasteboardType> *)types { (void)types; }
- (void)mouseDown:(NSEvent *)event { (void)event; }
- (void)mouseUp:(NSEvent *)event { (void)event; }
- (void)rightMouseDown:(NSEvent *)event { (void)event; }
- (void)rightMouseUp:(NSEvent *)event { (void)event; }
- (void)otherMouseDown:(NSEvent *)event { (void)event; }
- (void)otherMouseUp:(NSEvent *)event { (void)event; }
- (void)mouseMoved:(NSEvent *)event { (void)event; }
- (void)mouseDragged:(NSEvent *)event { (void)event; }
- (void)rightMouseDragged:(NSEvent *)event { (void)event; }
- (void)otherMouseDragged:(NSEvent *)event { (void)event; }
- (void)mouseEntered:(NSEvent *)event { (void)event; }
- (void)mouseExited:(NSEvent *)event { (void)event; }
- (void)scrollWheel:(NSEvent *)event { (void)event; }
- (void)keyDown:(NSEvent *)event { (void)event; }
- (void)keyUp:(NSEvent *)event { (void)event; }
- (void)flagsChanged:(NSEvent *)event { (void)event; }
- (void)magnifyWithEvent:(NSEvent *)event { (void)event; }
- (void)rotateWithEvent:(NSEvent *)event { (void)event; }
- (void)swipeWithEvent:(NSEvent *)event { (void)event; }
- (void)smartMagnifyWithEvent:(NSEvent *)event { (void)event; }
- (void)pressureChangeWithEvent:(NSEvent *)event { (void)event; }
- (void)tabletPoint:(NSEvent *)event { (void)event; }
- (void)tabletProximity:(NSEvent *)event { (void)event; }
- (BOOL)isAccessibilityElement { return NO; }
- (NSArray *)accessibilityChildren { return @[]; }
@end

@implementation AsbViewerWindow {
    AsbVmAudio *_audio;
    NSMenu *_powerMenu;
    NSMenu *_toolbarCommands;
    uint32_t _toolbarState;
    NSTimeInterval _toolbarDue;
    BOOL _microphoneInBackground;
    BOOL _usbChanging;
    __weak NSMenu *_usbMenu;
    NSInteger _fullscreenTransition;
    NSColor *_gridBackground;
    BOOL _gridOpaque;
    CAShapeLayer *_gridMask;
    id _gridDragMonitor;
    NSWindowLevel _gridDragLevel;
    CGAffineTransform _gridTransform;
    CGFloat _gridDragScale;
}
- (instancetype)initWithContentRect:(NSRect)rect styleMask:(NSWindowStyleMask)style backing:(NSBackingStoreType)backing defer:(BOOL)defer {
    self = [super initWithContentRect:rect styleMask:style backing:backing defer:defer];
    if (!self) return nil;
    self.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(stopAudio:) name:NSWindowWillCloseNotification object:self];
    [center addObserver:self selector:@selector(storageChanged:) name:AsbUsbStorageChanged object:nil];
    for (NSNotificationName name in @[NSWindowWillEnterFullScreenNotification, NSWindowWillExitFullScreenNotification,
                                      NSWindowDidEnterFullScreenNotification, NSWindowDidExitFullScreenNotification])
        [center addObserver:self selector:@selector(fullscreenChanged:) name:name object:self];
    for (NSNotificationName name in @[NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification,
                                      NSWindowWillMiniaturizeNotification, NSWindowDidDeminiaturizeNotification])
        [center addObserver:self selector:@selector(microphoneFocusChanged:) name:name object:self];
    for (NSNotificationName name in @[NSApplicationDidBecomeActiveNotification, NSApplicationDidResignActiveNotification])
        [center addObserver:self selector:@selector(microphoneFocusChanged:) name:name object:NSApp];
    return self;
}

- (void)microphoneFocusChanged:(NSNotification *)notification {
    BOOL focused = NSApp.isActive && self.isKeyWindow && !self.isMiniaturized && self.isVisible &&
        ![notification.name isEqualToString:NSWindowWillMiniaturizeNotification];
    asb_mic_viewer_focus(self.vmId, focused, _microphoneInBackground);
}

- (BOOL)canBecomeKeyWindow {
    return _inGrid || super.canBecomeKeyWindow;
}

- (void)placeInGrid:(NSWindow *)host frame:(NSRect)frame {
    if (self.viewerFullscreen) [self setFullscreenEnabled:NO];
    if (_fullscreenTransition || self.viewerFullscreen || self.attachedSheet) return;
    BOOL entering = !_inGrid;
    if (self.gridWillResize && !NSIsEmptyRect(frame) && (entering || !NSEqualSizes(frame.size, self.frame.size)))
        self.gridWillResize(frame.size);
    if (entering) {
        _inGrid = YES;
        self.toolbar = nil;
        _powerMenu = nil;
        _toolbarCommands = nil;
        if (self.isMiniaturized) [self deminiaturize:nil];
        [self orderOut:nil];
        self.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary;
        self.styleMask = NSWindowStyleMaskBorderless;
        self.hasShadow = NO;
        self.contentMinSize = NSZeroSize;
    }
    if (NSIsEmptyRect(frame)) {
        [self setGridPanelRect:NSZeroRect dragVmId:0];
        [self orderOut:nil];
        return;
    }
    BOOL showing = entering || !self.visible;
    if (!NSEqualRects(frame, self.frame)) [self setFrame:frame display:YES];
    if (self.parentWindow != host) [host addChildWindow:self ordered:NSWindowAbove];
    if (!self.visible) [self orderFront:nil];
    if (showing && self.gridDidShow) self.gridDidShow();
}

- (void)moveGridPreview {
    NSWindow *host = self.parentWindow;
    if (!host || !_gridDragMonitor) return;
    NSRect area = [host convertRectToScreen:host.contentLayoutRect];
    NSPoint mouse = NSEvent.mouseLocation;
    NSSize size = self.frame.size;
    CGFloat w = size.width * _gridDragScale, h = size.height * _gridDragScale;
    CGFloat x = MIN(MAX(mouse.x - w * 0.5, NSMinX(area)), NSMaxX(area) - w);
    CGFloat y = MIN(MAX(mouse.y - h - 12, NSMinY(area)), NSMaxY(area) - h);
    [self setFrameOrigin:NSMakePoint(round(x - (size.width - w) * 0.5), round(y - (size.height - h) * 0.5))];
}

- (void)setGridPanelRect:(NSRect)rect dragVmId:(uint64_t)dragVmId {
    if (!_inGrid) return;
    BOOL showing = !NSIsEmptyRect(rect);
    BOOL dragging = dragVmId && dragVmId == self.vmId && self.isVisible;
    BOOL ignore = showing || dragVmId;
    if (self.ignoresMouseEvents != ignore) self.ignoresMouseEvents = ignore;
    NSView *view = self.contentView;
    CALayer *layer = view.layer;
    BOOL overlaps = showing && NSIntersectsRect(self.frame, rect);
    if (!overlaps && !_gridMask && !dragging && !_gridDragMonitor) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!_gridMask && !_gridDragMonitor) {
        _gridBackground = self.backgroundColor;
        _gridOpaque = self.opaque;
        self.opaque = NO;
        self.backgroundColor = NSColor.clearColor;
    }
    if (_gridDragMonitor && !dragging) {
        [NSEvent removeMonitor:_gridDragMonitor];
        _gridDragMonitor = nil;
        layer.affineTransform = _gridTransform;
        self.level = _gridDragLevel;
        self.hasShadow = NO;
    }
    if (overlaps) {
        if (!_gridMask) {
            _gridMask = [CAShapeLayer layer];
            _gridMask.fillRule = kCAFillRuleEvenOdd;
            layer.mask = _gridMask;
        }
        NSRect local = [view convertRect:[self convertRectFromScreen:rect] fromView:nil];
        _gridMask.frame = layer.bounds;
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddRect(path, NULL, layer.bounds);
        CGPathAddRoundedRect(path, NULL, [view convertRectToLayer:local], 9, 9);
        _gridMask.path = path;
        CGPathRelease(path);
    } else if (_gridMask) {
        layer.mask = nil;
        _gridMask = nil;
    }
    if (dragging) {
        if (!_gridDragMonitor) {
            _gridTransform = layer.affineTransform;
            __weak AsbViewerWindow *weakSelf = self;
            _gridDragMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDragged handler:^NSEvent *(NSEvent *event) {
                [weakSelf moveGridPreview];
                return event;
            }];
            _gridDragLevel = self.level;
            self.level = MAX(_gridDragLevel, self.parentWindow.level) + 1;
            self.hasShadow = YES;
            [self orderFront:nil];
        }
        NSSize size = layer.bounds.size;
        CGFloat scale = MIN(1, MIN(320 / size.width, 190 / size.height));
        _gridDragScale = scale;
        CGFloat dx = (0.5 - layer.anchorPoint.x) * size.width * (1 - scale);
        CGFloat dy = (0.5 - layer.anchorPoint.y) * size.height * (1 - scale);
        layer.affineTransform = CGAffineTransformConcat(_gridTransform, CGAffineTransformMake(scale, 0, 0, scale, dx, dy));
        [self moveGridPreview];
    } else if (!overlaps) {
        self.backgroundColor = _gridBackground;
        self.opaque = _gridOpaque;
        _gridBackground = nil;
    }
    [CATransaction commit];
}

- (void)close {
    if (_inGrid) {
        [self setGridPanelRect:NSZeroRect dragVmId:0];
        [self.parentWindow removeChildWindow:self];
    }
    [super close];
}

- (BOOL)viewerFullscreen {
    return (self.styleMask & NSWindowStyleMaskFullScreen) != 0;
}

- (BOOL)canChangeFullscreen {
    return !_inGrid && !_fullscreenTransition && self.isVisible && !self.isMiniaturized && !self.attachedSheet && self.screen;
}

- (void)toggleFullScreen:(id)sender {
    if (![self canChangeFullscreen]) return;
    _fullscreenTransition = self.viewerFullscreen ? -1 : 1;
    [super toggleFullScreen:sender];
}

- (BOOL)setFullscreenEnabled:(BOOL)enabled {
    if (_fullscreenTransition) return _fullscreenTransition == (enabled ? 1 : -1);
    if (self.viewerFullscreen == enabled) return YES;
    if (![self canChangeFullscreen]) return NO;
    [self toggleFullScreen:nil];
    return YES;
}

- (void)fullscreenChanged:(NSNotification *)notification {
    if ([notification.name isEqualToString:NSWindowWillEnterFullScreenNotification]) _fullscreenTransition = 1;
    else if ([notification.name isEqualToString:NSWindowWillExitFullScreenNotification]) _fullscreenTransition = -1;
    else [self fullscreenTransitionFinished];
}

- (void)fullscreenTransitionFinished {
    _fullscreenTransition = 0;
    asb_events_changed();
}

- (void)startAudio {
    if (_audio) return;
    NSNumber *background = [VmDir displaySettingsForVm:self.vmName][@"microphoneInBackground"];
    _microphoneInBackground = [background isKindOfClass:NSNumber.class] && background.intValue == 1;
    _audio = [[AsbVmAudio alloc] initWithVmId:self.vmId];
    [self microphoneFocusChanged:nil];
}

- (void)installToolbarWithPowerMenu:(NSMenu *)menu {
    _powerMenu = menu;
    _toolbarCommands = [NSMenu new];
    [self populateViewerMenu:_toolbarCommands];
    _toolbarState = UINT32_MAX;
    _toolbarDue = 0;
    self.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;
    NSToolbar *toolbar = [[NSToolbar alloc] initWithIdentifier:[NSString stringWithFormat:@"Viewer-%llu", (unsigned long long)self.vmId]];
    toolbar.displayMode = NSToolbarDisplayModeIconOnly;
    toolbar.delegate = self;
    self.toolbar = toolbar;
    [self refreshViewerToolbar];
}

- (NSArray<NSToolbarItemIdentifier> *)toolbarDefaultItemIdentifiers:(NSToolbar *)toolbar {
    NSMutableArray *items = [@[NSToolbarFlexibleSpaceItemIdentifier] mutableCopy];
    for (size_t i = 0; i < sizeof(asb_viewer_toolbar_order) / sizeof(asb_viewer_toolbar_order[0]); ++i) {
        uint32_t tag = asb_viewer_toolbar_order[i];
        if (tag != ASB_VIEWER_MUTE && ![_toolbarCommands itemWithTag:tag]) continue;
        if (tag == ASB_VIEWER_HOTKEYS || tag == ASB_VIEWER_MATCH) [items addObject:NSToolbarSpaceItemIdentifier];
        [items addObject:@(tag).stringValue];
    }
    if ([_toolbarCommands itemWithTag:ASB_VIEWER_HDR] || [_toolbarCommands itemWithTag:ASB_VIEWER_AUTO_DISPLAYS])
        [items addObject:@"options"];
    [items addObject:@"power"];
    return items;
}

- (NSToolbarItem *)toolbar:(NSToolbar *)toolbar itemForItemIdentifier:(NSToolbarItemIdentifier)identifier
    willBeInsertedIntoToolbar:(BOOL)inserting {
    NSInteger tag = identifier.integerValue;
    BOOL power = [identifier isEqual:@"power"];
    BOOL options = [identifier isEqual:@"options"];
    if (!tag && !power && !options) return nil;
    NSMenuItem *command = tag ? [_toolbarCommands itemWithTag:tag] : nil;
    NSToolbarItem *item;
    if (power || options || tag == ASB_VIEWER_MICROPHONE || tag == ASB_VIEWER_USB) {
        NSMenuToolbarItem *button = [[NSMenuToolbarItem alloc] initWithItemIdentifier:identifier];
        button.showsIndicator = NO;
        if (power) button.menu = _powerMenu;
        else {
            NSMenu *menu = [NSMenu new];
            menu.identifier = tag == ASB_VIEWER_USB ? @"usb" : identifier;
            menu.delegate = self;
            menu.autoenablesItems = NO;
            button.menu = menu;
        }
        item = button;
    } else {
        item = [[NSToolbarItem alloc] initWithItemIdentifier:identifier];
        item.target = tag == ASB_VIEWER_MUTE ? self : command.target;
        item.action = tag == ASB_VIEWER_MUTE ? @selector(toggleAudioMute:) : command.action;
    }
    item.tag = tag;
    item.autovalidates = NO;
    item.label = power ? @"Power" : options ? @"Window options" :
        tag == ASB_VIEWER_MUTE ? @"Mute audio" : tag == ASB_VIEWER_USB ? @"USB devices" : command.title;
    item.toolTip = item.label;
    NSString *symbol = nil;
    switch (tag) {
        case ASB_VIEWER_SAS: item.title = @"Ctrl+Alt+Del"; break;
        case ASB_VIEWER_MICROPHONE: symbol = @"mic"; break;
        case ASB_VIEWER_MUTE: symbol = @"speaker.wave.2"; break;
        case ASB_VIEWER_USB: symbol = @"cable.connector"; break;
        case ASB_VIEWER_CLIPBOARD: symbol = @"list.clipboard"; break;
        case ASB_VIEWER_FILES: symbol = @"folder"; break;
        case ASB_VIEWER_HOTKEYS: symbol = @"keyboard"; break;
        case ASB_VIEWER_MATCH: symbol = @"arrow.left.and.right.square"; break;
        case ASB_VIEWER_FULLSCREEN: symbol = @"arrow.up.left.and.arrow.down.right"; break;
        default: symbol = power ? @"power" : @"gearshape"; break;
    }
    if (symbol) item.image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:item.label];
    return item;
}

- (void)refreshViewerToolbar {
    if (!self.toolbar || !self.visible || self.isMiniaturized || self.inGrid) return;
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    if (now < _toolbarDue) return;
    _toolbarDue = now + 0.25;
    uint32_t state = self.sharingState;
    if (self.displayOptions) state |= self.displayOptions(nil);
    if ([self canChangeFullscreen]) state |= ASB_VIEWER_FULLSCREEN;
    if (self.viewerFullscreen) state |= ASB_VIEWER_FULLSCREEN << 16;
    if (self.attachedSheet) state &= 0xffff0000u;
    if (state == _toolbarState) return;
    _toolbarState = state;
    uint32_t checked = state >> 16;
    for (NSToolbarItem *item in self.toolbar.items) {
        if (!item.tag) continue;
        item.enabled = (state & item.tag) != 0;
        BOOL on = (checked & item.tag) != 0;
        if (item.tag == ASB_VIEWER_MICROPHONE) {
            BOOL recording = checked & ASB_VIEWER_MIC_IN_USE;
            BOOL idle = checked & ASB_VIEWER_MIC_IDLE;
            BOOL active = checked & ASB_VIEWER_MIC_ACTIVE;
            item.toolTip = recording ? @"Microphone shared — guest capture active" :
                idle ? @"Microphone shared — guest capture idle" : active ? @"Microphone shared — guest capture status unavailable" :
                checked & ASB_VIEWER_MIC_ENABLED ? @"Microphone paused" : on ? @"Microphone muted" : item.label;
            NSImage *mic = [NSImage imageWithSystemSymbolName:@"mic" accessibilityDescription:item.toolTip];
            item.image = [NSImage imageWithSize:NSMakeSize(20, 18) flipped:NO drawingHandler:^BOOL(NSRect rect) {
                [mic drawInRect:NSMakeRect(1, 0, 13, 18)];
                NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(14, 12, 5, 5)];
                if (recording || idle) {
                    [(recording ? NSColor.blackColor : [NSColor colorWithSRGBRed:0.5 green:1.0/3 blue:0 alpha:1]) setStroke];
                    [dot stroke];
                }
                NSColor *color = [NSColor colorWithSRGBRed:1 green:(idle ? 192.0/255 : 0) blue:0 alpha:1];
                [(idle || active ? color : NSColor.systemGrayColor) set];
                if (active && !recording && !idle) [dot stroke]; else [dot fill];
                return YES;
            }];
        } else if (item.tag == ASB_VIEWER_MUTE || item.tag == ASB_VIEWER_FULLSCREEN) {
            BOOL mute = item.tag == ASB_VIEWER_MUTE;
            item.toolTip = mute ? (on ? @"Unmute audio" : @"Mute audio") : (on ? @"Exit Full Screen" : @"Enter Full Screen");
            NSString *symbol = mute ? (on ? @"speaker.slash" : @"speaker.wave.2") :
                (on ? @"arrow.down.right.and.arrow.up.left" : @"arrow.up.left.and.arrow.down.right");
            item.image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:item.toolTip];
        } else if (item.tag & (ASB_VIEWER_USB | ASB_VIEWER_CLIPBOARD | ASB_VIEWER_HOTKEYS | ASB_VIEWER_MATCH)) {
            item.style = on ? NSToolbarItemStyleProminent : NSToolbarItemStylePlain;
        }
    }
}

- (void)stopAudio:(NSNotification *)notification {
    if (!_audio) return;
    asb_mic_viewer_focus(self.vmId, NO, NO);
    [_audio stop];
    _audio = nil;
}

- (void)toggleAudioMute:(id)sender {
    _audio.audioMuted = !_audio.audioMuted;
}

- (uint32_t)sharingState {
    AsbUsbPort *usb = asb_mac_vm_usb(self.vmId);
    uint32_t state = asb_viewer_sharing_state(asb_mic_status(self.vmId), _audio != nil, _audio.audioMuted,
        asb_mac_vm_clipboard_sharing_enabled(self.vmId), asb_file_supported(self.vmId),
        usb.storageOnline && !_usbChanging ? (int)usb.connectedDevices.count : -1);
    return self.attachedSheet ? state & 0xffff0000u : state;
}

- (void)toggleClipboardSharing:(id)sender {
    (void)sender;
    asb_mac_vm_set_clipboard_sharing_enabled(self.vmId, !asb_mac_vm_clipboard_sharing_enabled(self.vmId));
}

- (void)populateViewerMenu:(NSMenu *)menu {
    [menu removeAllItems];
    uint32_t state = self.sharingState;
    NSMenuItem *share = [menu addItemWithTitle:@"Share microphone" action:nil keyEquivalent:@""];
    share.tag = ASB_VIEWER_MICROPHONE;
    share.enabled = (state & ASB_VIEWER_MICROPHONE) != 0;
    share.state = (state >> 16) & ASB_VIEWER_MICROPHONE ? NSControlStateValueOn : NSControlStateValueOff;
    if (share.enabled) {
        NSMenu *inputs = [NSMenu new];
        inputs.delegate = self;
        share.submenu = inputs;
    }
    if (_audio) {
        NSMenuItem *mute = [menu addItemWithTitle:@"Mute audio" action:@selector(toggleAudioMute:) keyEquivalent:@""];
        mute.target = self;
        mute.tag = ASB_VIEWER_MUTE;
        mute.state = _audio.audioMuted ? NSControlStateValueOn : NSControlStateValueOff;
    }
    if (asb_mac_vm_usb(self.vmId)) {
        NSMenuItem *usb = [menu addItemWithTitle:@"USB devices" action:nil keyEquivalent:@""];
        usb.tag = ASB_VIEWER_USB;
        usb.enabled = (state & ASB_VIEWER_USB) != 0;
        usb.state = (state >> 16) & ASB_VIEWER_USB ? NSControlStateValueOn : NSControlStateValueOff;
        if (usb.enabled) {
            usb.submenu = [NSMenu new];
            usb.submenu.identifier = @"usb";
            usb.submenu.autoenablesItems = NO;
            usb.submenu.delegate = self;
        }
    }
    NSMenuItem *clipboard = [menu addItemWithTitle:@"Share clipboard" action:@selector(toggleClipboardSharing:) keyEquivalent:@""];
    clipboard.tag = ASB_VIEWER_CLIPBOARD;
    clipboard.target = self;
    clipboard.state = (state >> 16) & ASB_VIEWER_CLIPBOARD ? NSControlStateValueOn : NSControlStateValueOff;
    NSMenuItem *files=[menu addItemWithTitle:@"File transfer" action:@selector(openFileTransfer:) keyEquivalent:@""];
    files.tag = ASB_VIEWER_FILES;
    files.target=self;files.enabled=(state & ASB_VIEWER_FILES) != 0;
    if (self.displayOptions) self.displayOptions(menu);
    NSInteger match = [menu indexOfItemWithTag:ASB_VIEWER_MATCH];
    NSMenuItem *fullscreen = [menu insertItemWithTitle:self.viewerFullscreen ? @"Exit Full Screen" : @"Enter Full Screen"
        action:@selector(toggleFullScreen:) keyEquivalent:@"" atIndex:match < 0 ? menu.numberOfItems : match + 1];
    fullscreen.tag = ASB_VIEWER_FULLSCREEN;
    fullscreen.target = self;
    fullscreen.enabled = [self canChangeFullscreen];
}

- (void)menuNeedsUpdate:(NSMenu *)inputs {
    [inputs removeAllItems];
    if ([inputs.identifier isEqualToString:@"options"]) {
        if (self.displayOptions) self.displayOptions(inputs);
        for (NSMenuItem *item in inputs.itemArray)
            if (!(item.tag & (ASB_VIEWER_HDR | ASB_VIEWER_AUTO_DISPLAYS))) [inputs removeItem:item];
        return;
    }
    if ([inputs.identifier isEqualToString:@"usb"]) {
        [self populateUSBMenu:inputs];
        return;
    }
    NSMenuItem *off = [inputs addItemWithTitle:@"Off" action:@selector(shareInput:) keyEquivalent:@""];
    off.target = self;
    off.state = asb_mic_status(self.vmId).authorized ? NSControlStateValueOff : NSControlStateValueOn;
    NSArray *types = @[AVCaptureDeviceTypeMicrophone, AVCaptureDeviceTypeExternal];
    AVCaptureDeviceDiscoverySession *discovery = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
        mediaType:AVMediaTypeAudio position:AVCaptureDevicePositionUnspecified];
    for (AVCaptureDevice *device in discovery.devices) {
        NSMenuItem *item = [inputs addItemWithTitle:device.localizedName action:@selector(shareInput:) keyEquivalent:@""];
        item.representedObject = device.uniqueID;
        item.target = self;
        if (asb_mic_selected(self.vmId, device.uniqueID.UTF8String)) item.state = NSControlStateValueOn;
    }
    if (inputs.numberOfItems == 1)
        [inputs addItemWithTitle:@"No microphone available" action:nil keyEquivalent:@""].enabled = NO;
    [inputs addItem:NSMenuItem.separatorItem];
    NSMenuItem *background = [inputs addItemWithTitle:@"Send microphone audio when this VM is in the background"
        action:@selector(toggleMicrophoneBackground:) keyEquivalent:@""];
    background.target = self;
    background.state = _microphoneInBackground ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)toggleMicrophoneBackground:(id)sender {
    (void)sender;
    _microphoneInBackground = !_microphoneInBackground;
    [self microphoneFocusChanged:nil];
    NSError *error = nil;
    if (![VmDir saveDisplaySettings:@{@"microphoneInBackground": @(_microphoneInBackground)} forVm:self.vmName error:&error])
        NSLog(@"IDD [%@]: Could not save display settings: %@", self.vmName, error);
}

- (void)shareInput:(NSMenuItem *)item {
    NSString *device = item.representedObject;
    if (!device.length) {
        asb_mic_configure(self.vmId, 0, "");
        return;
    }
    __weak AsbViewerWindow *weakSelf = self;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
        dispatch_async(dispatch_get_main_queue(), ^{
            AsbViewerWindow *window = weakSelf;
            if (!window.isVisible) return;
            if (granted) asb_mic_configure(window.vmId, 1, device.UTF8String);
            else {
                NSAlert *alert = [NSAlert new];
                alert.messageText = @"Microphone access is disabled";
                alert.informativeText = @"Allow App Sandbox in System Settings under Privacy & Security, then Microphone.";
                [alert beginSheetModalForWindow:window completionHandler:nil];
            }
        });
    }];
}

- (void)menuWillOpen:(NSMenu *)menu {
    if ([menu.identifier isEqualToString:@"usb"]) _usbMenu = menu;
}

- (void)menuDidClose:(NSMenu *)menu {
    if (_usbMenu == menu) _usbMenu = nil;
}

- (void)updateUSBItem:(NSMenuItem *)item port:(AsbUsbPort *)port device:(NSDictionary *)device {
    int disabled = 0;
    NSString *action = item.state == NSControlStateValueOff ? @"Connect" :
        @(asb_usb_action([device[@"storageState"] UTF8String], &disabled));
    if (device) item.representedObject = @{@"port":port, @"device":device};
    else {
        action = @"Disconnected";
        item.state = NSControlStateValueOff;
    }
    item.title = [NSString stringWithFormat:@"%@ %@", action, item.representedObject[@"device"][@"name"]];
    item.enabled = device && !disabled;
}

- (void)refreshUSBItems:(NSArray<NSMenuItem *> *)items port:(AsbUsbPort *)port {
    NSArray *current = port.connectedDevices;
    for (NSMenuItem *item in items) {
        if (item.action != @selector(chooseUSB:) || item.state != NSControlStateValueOn ||
            item.representedObject[@"port"] != port) continue;
        NSString *deviceId = item.representedObject[@"device"][@"deviceId"];
        NSDictionary *match = nil;
        for (NSDictionary *device in current)
            if ([device[@"deviceId"] isEqual:deviceId]) { match = device; break; }
        [self updateUSBItem:item port:port device:match];
    }
}

- (void)storageChanged:(NSNotification *)notification {
    if (_usbMenu && asb_mac_vm_usb(self.vmId) == notification.object)
        [self refreshUSBItems:_usbMenu.itemArray port:notification.object];
}

- (void)populateUSBMenu:(NSMenu *)menu {
    AsbUsbPort *port = asb_mac_vm_usb(self.vmId);
    NSDictionary *state = port.storageOnline && !_usbChanging ? port.status : nil;
    if (![state[@"supported"] boolValue]) {
        [menu addItemWithTitle:@"USB devices are unavailable" action:nil keyEquivalent:@""].enabled = NO;
        return;
    }
    NSArray *connected = state[@"connected"], *available = state[@"available"];
    BOOL full = connected.count >= [state[@"capacity"] unsignedIntegerValue];
    for (int connect = 0; connect <= 1; ++connect) {
        NSArray *devices = connect ? available : connected;
        if (connect && connected.count) [menu addItem:NSMenuItem.separatorItem];
        if (connect && (full || !devices.count)) {
            NSString *message = full ? @"All USB ports are in use" : @"No USB devices available";
            [menu addItemWithTitle:message action:nil keyEquivalent:@""].enabled = NO;
            break;
        }
        if (!devices.count) continue;
        NSString *heading = connect ? @"Available" : @"Connected to this VM";
        [menu addItemWithTitle:heading action:nil keyEquivalent:@""].enabled = NO;
        for (NSDictionary *device in devices) {
            NSMenuItem *item = [menu addItemWithTitle:@"" action:@selector(chooseUSB:) keyEquivalent:@""];
            item.target = self;
            item.state = connect ? NSControlStateValueOff : NSControlStateValueOn;
            [self updateUSBItem:item port:port device:device];
        }
    }
    if (!full && available.count) {
        [menu addItem:NSMenuItem.separatorItem];
        [menu addItemWithTitle:@"Connecting gives this VM exclusive device access." action:nil keyEquivalent:@""].enabled = NO;
    }
}

- (void)chooseUSB:(NSMenuItem *)item {
    AsbUsbPort *port = item.representedObject[@"port"];
    NSDictionary *device = item.representedObject[@"device"];
    BOOL connect = item.state == NSControlStateValueOff;
    NSString *state = device[@"storageState"];
    if (!port.storageOnline || _usbChanging || self.attachedSheet || asb_mac_vm_usb(self.vmId) != port) return;
    void (^apply)(BOOL) = ^(BOOL force) {
        if (!self.isVisible || self->_usbChanging || !port.storageOnline || asb_mac_vm_usb(self.vmId) != port) return;
        self->_usbChanging = YES;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            uint32_t result = [port setDevice:device[@"deviceId"] connected:connect force:force];
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_usbChanging = NO;
                if (!result || !self.isVisible || self.attachedSheet || asb_mac_vm_usb(self.vmId) != port) return;
                NSAlert *failure = [NSAlert new];
                failure.messageText = @"Could not change the USB connection.";
                failure.informativeText = result == ASB_USB_AGENT_REQUIRED ?
                    @ASB_USB_AGENT_REQUIRED_MESSAGE :
                    result == ASB_USB_DRIVE_BUSY ? @ASB_USB_DRIVE_BUSY_MESSAGE :
                    @"The device may be busy, disconnected or unsupported.";
                [failure beginSheetModalForWindow:self completionHandler:nil];
            });
        });
    };
    int retry;
    const char *message = asb_usb_eject_warning(state.UTF8String, state && asb_file_pending(self.vmId), &retry);
    if (message) {
        NSAlert *warning = [NSAlert new];
        warning.alertStyle = NSAlertStyleWarning;
        warning.messageText = [NSString stringWithFormat:@"Disconnect %@?", device[@"name"]];
        warning.informativeText = @(message);
        [warning addButtonWithTitle:@"Cancel"];
        if (retry) [warning addButtonWithTitle:@"Eject safely"];
        [warning addButtonWithTitle:@"Disconnect anyway"];
        [warning beginSheetModalForWindow:self completionHandler:^(NSModalResponse response) {
            if (response == NSAlertSecondButtonReturn) apply(!retry);
            else if (retry && response == NSAlertThirdButtonReturn) apply(YES);
        }];
    } else apply(NO);
}

- (void)openFileTransfer:(id)sender {
    (void)sender;
    if (asb_file_supported(self.vmId)) asb_mac_open_file_explorer(self,self.vmId);
}

- (BOOL)makeFirstResponder:(NSResponder *)responder {
    if ([responder isKindOfClass:NSView.class]) {
        for (NSView *view=(NSView *)responder;view;view=view.superview)
            if ([view isKindOfClass:AsbOverlayWebView.class]) return NO;
    }
    return [super makeFirstResponder:responder];
}

- (void)dealloc {
    [self stopAudio:nil];
    if (_gridDragMonitor) [NSEvent removeMonitor:_gridDragMonitor];
    [NSNotificationCenter.defaultCenter removeObserver:self];
}
@end

@implementation AsbVmMenuPanel {
    __weak AsbViewerWindow *_viewer;
    AsbVmMenuPanel *_submenu;
    NSInteger _submenuTag;
    NSArray<NSMenuItem *> *_items;
    void (^_select)(NSString *);
    id _outsideClick;
    NSButton *_highlight;
}

static AsbVmMenuPanel *activeVmMenu;

+ (void)showInWindow:(NSWindow *)host atPoint:(NSPoint)point alignRight:(BOOL)alignRight
              viewer:(AsbViewerWindow *)viewer toolbar:(NSUInteger)toolbar shortcut:(NSInteger)shortcut
             actions:(NSArray<NSDictionary *> *)actions
              select:(void (^)(NSString *))select {
    AsbVmMenuPanel *parent = host == activeVmMenu ? activeVmMenu : nil;
    if (!parent) [activeVmMenu dismiss];
    if (!host.visible || !host.screen || host.attachedSheet) return;
    NSMenu *options = [NSMenu new];
    options.autoenablesItems = NO;
    [viewer populateViewerMenu:options];
    NSString *title = @"Window Options";
    if (shortcut) {
        NSMenuItem *item = [options itemWithTag:shortcut];
        if (!item.enabled) return;
        if (!item.submenu) {
            if (item.target && item.action) [NSApp sendAction:item.action to:item.target from:item];
            return;
        }
        title = item.title;
        options = item.submenu;
        [options.delegate menuNeedsUpdate:options];
        actions = nil;
        toolbar = 0;
    }
    for (NSMenuItem *item in options.itemArray)
        if (item.tag & toolbar & ASB_VIEWER_TOOLBAR) [options removeItem:item];
    NSMutableArray<NSMenuItem *> *items = [options.itemArray mutableCopy];
    for (NSDictionary *entry in actions) {
        if (items.count && ([entry[@"action"] isEqual:@"log"] || [items.lastObject.representedObject isEqual:@"log"]))
            [items addObject:NSMenuItem.separatorItem];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:entry[@"label"] action:nil keyEquivalent:@""];
        item.enabled = YES;
        item.representedObject = entry[@"action"];
        [items addObject:item];
    }
    if (!items.count) return;
    NSFont *font = [NSFont systemFontOfSize:13];
    NSRect area = NSInsetRect(host.screen.visibleFrame, 6, 6);
    BOOL showHeading = viewer && !parent;
    CGFloat topInset = showHeading ? 29 : 6;
    CGFloat width = 206, height = topInset + 6;
    NSInteger rows = 0;
    for (NSMenuItem *item in items) {
        width = MAX(width, ceil([item.title sizeWithAttributes:@{NSFontAttributeName:font}].width) + 48);
        if (item.isSeparatorItem) height += 9;
        else rows++;
    }
    width = MIN(width, NSWidth(area));
    CGFloat rowHeight = MIN(28, floor((NSHeight(area) - height) / MAX(1, rows)));
    height += rows * rowHeight;
    CGFloat x = alignRight ? point.x - width : point.x;
    CGFloat y = point.y - height;
    if (parent && x + width > NSMaxX(area)) x = NSMinX(parent.frame) - width + 1;
    if (!parent && y < NSMinY(area) && point.y + height <= NSMaxY(area)) y = point.y;
    NSRect frame = NSMakeRect(MIN(MAX(x, NSMinX(area)), NSMaxX(area) - width),
                              MIN(MAX(y, NSMinY(area)), NSMaxY(area) - height), width, height);
    AsbVmMenuPanel *panel = [[self alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered defer:NO];
    panel->_viewer = viewer;
    panel->_submenuTag = shortcut;
    panel->_items = items;
    panel->_select = [select copy];
    panel.releasedWhenClosed = NO;
    panel.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary;
    panel.level = host.level + 1;
    panel.opaque = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.hasShadow = YES;
    panel.acceptsMouseMovedEvents = YES;
    panel.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    NSView *view = panel.contentView;
    view.wantsLayer = YES;
    view.layer.backgroundColor = [NSColor colorWithSRGBRed:0.13 green:0.134 blue:0.15 alpha:1].CGColor;
    view.layer.cornerRadius = 9;
    view.layer.borderColor = [NSColor colorWithWhite:1 alpha:0.14].CGColor;
    view.layer.borderWidth = 1;
    if (showHeading) {
        NSTextField *heading = [NSTextField labelWithString:title];
        heading.font = [NSFont systemFontOfSize:11 weight:NSFontWeightSemibold];
        heading.textColor = [NSColor colorWithWhite:1 alpha:0.67];
        heading.frame = NSMakeRect(15, height - 24, width - 30, 16);
        [view addSubview:heading];
    }
    CGFloat top = height - topInset;
    NSInteger index = 0;
    for (NSMenuItem *item in items) {
        NSInteger tag = index++;
        if (item.isSeparatorItem) {
            NSBox *line = [NSBox new];
            line.boxType = NSBoxSeparator;
            line.frame = NSMakeRect(10, top - 5, width - 20, 1);
            [view addSubview:line];
            top -= 9;
            continue;
        }
        top -= rowHeight;
        NSButton *button = [NSButton buttonWithTitle:item.title target:panel action:@selector(choose:)];
        button.bordered = NO;
        button.alignment = NSTextAlignmentLeft;
        button.enabled = item.enabled;
        button.tag = tag;
        button.frame = NSMakeRect(6, top, width - 12, rowHeight);
        button.wantsLayer = YES;
        button.layer.cornerRadius = 5;
        NSMutableParagraphStyle *style = [NSMutableParagraphStyle new];
        style.firstLineHeadIndent = 24;
        style.lineBreakMode = NSLineBreakByTruncatingMiddle;
        NSColor *color = [item.representedObject isEqual:@"delete"] || [item.representedObject isEqual:@"stop"]
            ? [NSColor colorWithSRGBRed:1 green:0.53 blue:0.53 alpha:1] : NSColor.whiteColor;
        button.attributedTitle = [[NSAttributedString alloc] initWithString:item.title attributes:@{
            NSFontAttributeName:font, NSParagraphStyleAttributeName:style,
            NSForegroundColorAttributeName:item.enabled ? color : [color colorWithAlphaComponent:0.4]}];
        [button setAccessibilityLabel:item.title];
        if (item.submenu) {
            NSTextField *arrow = [NSTextField labelWithString:@"›"];
            arrow.frame = NSMakeRect(width - 31, floor((rowHeight - 18) / 2), 12, 18);
            arrow.textColor = [NSColor colorWithWhite:1 alpha:0.67];
            [button addSubview:arrow];
        }
        if (item.state == NSControlStateValueOn) {
            NSTextField *tick = [NSTextField labelWithString:@"✓"];
            tick.frame = NSMakeRect(7, floor((rowHeight - 18) / 2), 16, 18);
            tick.textColor = [NSColor colorWithSRGBRed:0.54 green:0.73 blue:1 alpha:item.enabled ? 1 : 0.5];
            [button addSubview:tick];
            [button setAccessibilityValue:@YES];
        }
        [view addSubview:button];
    }
    if (parent) {
        parent->_submenu = panel;
        [parent addChildWindow:panel ordered:NSWindowAbove];
        [panel orderFront:nil];
        return;
    }
    activeVmMenu = panel;
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:panel selector:@selector(storageChanged:) name:AsbUsbStorageChanged object:nil];
    for (NSWindow *owner in (viewer && viewer != host ? @[host, viewer] : @[host])) {
        for (NSNotificationName name in @[NSWindowWillCloseNotification, NSWindowWillMiniaturizeNotification,
                                          NSWindowDidMoveNotification, NSWindowDidResizeNotification])
            [center addObserver:panel selector:@selector(ownerChanged:) name:name object:owner];
    }
    if (viewer.inGrid)
        [center addObserver:panel selector:@selector(ownerChanged:) name:NSWindowDidChangeOcclusionStateNotification object:viewer];
    [center addObserver:panel selector:@selector(ownerChanged:) name:NSApplicationDidResignActiveNotification object:NSApp];
    __weak AsbVmMenuPanel *weakPanel = panel;
    panel->_outsideClick = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown
        handler:^NSEvent *(NSEvent *event) {
            AsbVmMenuPanel *menu = weakPanel;
            if (!menu || event.window == menu || (menu->_submenu && event.window == menu->_submenu)) return event;
            [menu dismiss];
            return nil;
        }];
    [panel makeKeyAndOrderFront:nil];
}

- (BOOL)canBecomeKeyWindow { return !self.parentWindow; }

- (void)ownerChanged:(NSNotification *)notification {
    (void)notification;
    [self dismiss];
}

- (void)storageChanged:(NSNotification *)notification {
    AsbVmMenuPanel *panel = _submenu ?: self;
    if (panel->_submenuTag != ASB_VIEWER_USB || notification.object != asb_mac_vm_usb(_viewer.vmId)) return;
    [_viewer refreshUSBItems:panel->_items port:notification.object];
    for (NSView *view in panel.contentView.subviews) {
        if (![view isKindOfClass:NSButton.class]) continue;
        NSButton *button = (NSButton *)view;
        NSMenuItem *item = panel->_items[button.tag];
        if (item.action != @selector(chooseUSB:)) continue;
        button.enabled = item.enabled;
        if (item.state == NSControlStateValueOff && !item.enabled) {
            for (NSView *tick in button.subviews) tick.hidden = YES;
            [button setAccessibilityValue:@NO];
        }
        NSMutableAttributedString *title = [button.attributedTitle mutableCopy];
        [title.mutableString setString:item.title];
        [title addAttribute:NSForegroundColorAttributeName value:[NSColor colorWithWhite:1 alpha:item.enabled ? 1 : 0.4]
                      range:NSMakeRange(0, title.length)];
        button.attributedTitle = title;
        [button setAccessibilityLabel:item.title];
    }
}

- (void)resignKeyWindow {
    [super resignKeyWindow];
    [self dismiss];
}

- (void)closeSubmenu {
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(updateSubmenu) object:nil];
    if (!_submenu) return;
    [self removeChildWindow:_submenu];
    [_submenu orderOut:nil];
    _submenu = nil;
}

- (void)dismiss {
    if (activeVmMenu != self || !_outsideClick) return;
    [self closeSubmenu];
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [NSEvent removeMonitor:_outsideClick];
    _outsideClick = nil;
    [self orderOut:nil];
    activeVmMenu = nil;
}

- (void)choose:(NSButton *)button {
    NSMenuItem *item = _items[button.tag];
    AsbViewerWindow *viewer = _viewer;
    void (^select)(NSString *) = _select;
    NSInteger submenu = _submenuTag;
    if (item.submenu && viewer && !viewer.attachedSheet && (!viewer.inGrid || viewer.visible)) {
        if (_submenu && _submenu->_submenuTag == item.tag) return;
        [self closeSubmenu];
        [self highlight:button];
        NSPoint point = [self convertPointToScreen:NSMakePoint(NSWidth(self.frame) - 1, NSMaxY(button.frame) + 6)];
        [AsbVmMenuPanel showInWindow:self atPoint:point alignRight:NO
                             viewer:viewer toolbar:0 shortcut:item.tag actions:nil select:nil];
        return;
    }
    [activeVmMenu dismiss];
    if (viewer.inGrid && !viewer.visible) return;
    if (item.representedObject && !item.action) {
        if (select) select(item.representedObject);
    } else if (viewer && !viewer.attachedSheet && item.target) {
        NSMenu *current = [NSMenu new];
        current.autoenablesItems = NO;
        [viewer populateViewerMenu:current];
        if (submenu) {
            current = [current itemWithTag:submenu].submenu;
            [current.delegate menuNeedsUpdate:current];
        }
        for (NSMenuItem *option in current.itemArray) {
            if (option.representedObject != item.representedObject && ![option.representedObject isEqual:item.representedObject]) continue;
            if (option.action == item.action && option.target == item.target && option.enabled && option.state == item.state) {
                [NSApp sendAction:option.action to:option.target from:option];
                break;
            }
        }
    }
}

- (void)highlight:(NSButton *)button {
    _highlight.layer.backgroundColor = nil;
    _highlight = button;
    button.layer.backgroundColor = [NSColor colorWithWhite:1 alpha:0.1].CGColor;
}

- (void)updateSubmenu {
    if (activeVmMenu != self || !_highlight) return;
    if (!NSPointInRect(self.mouseLocationOutsideOfEventStream, _highlight.frame)) {
        if (!_submenu) [self highlight:nil];
        return;
    }
    if (_items[_highlight.tag].submenu) [self choose:_highlight];
    else [self closeSubmenu];
}

- (void)sendEvent:(NSEvent *)event {
    if (event.type == NSEventTypeMouseMoved) {
        NSButton *hover = nil;
        for (NSView *view in self.contentView.subviews) {
            if ([view isKindOfClass:NSButton.class] && [(NSButton *)view isEnabled] && NSPointInRect(event.locationInWindow, view.frame))
                hover = (NSButton *)view;
        }
        if (_highlight != hover && (hover || !_submenu)) {
            [self highlight:hover];
            [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(updateSubmenu) object:nil];
            if (hover && (_submenu || _items[hover.tag].submenu))
                [self performSelector:@selector(updateSubmenu) withObject:nil afterDelay:0.18];
        }
    } else if (event.type == NSEventTypeKeyDown) {
        if (_submenu && (event.keyCode == kVK_LeftArrow || event.keyCode == kVK_Escape)) {
            [self closeSubmenu];
            return;
        }
        if (event.keyCode == kVK_Escape) { [self dismiss]; return; }
        if (event.keyCode == kVK_RightArrow && _highlight && _items[_highlight.tag].submenu) {
            [self choose:_highlight];
            return;
        }
        AsbVmMenuPanel *menu = _submenu ?: self;
        if (event.keyCode == kVK_Return || event.keyCode == kVK_Space) { [menu->_highlight performClick:nil]; return; }
        if (event.keyCode == kVK_DownArrow || event.keyCode == kVK_UpArrow || event.keyCode == kVK_Tab) {
            BOOL back = event.keyCode == kVK_UpArrow || (event.keyCode == kVK_Tab && (event.modifierFlags & NSEventModifierFlagShift));
            NSArray *views = menu.contentView.subviews;
            NSInteger count = views.count;
            NSInteger i = menu->_highlight ? [views indexOfObject:menu->_highlight] : (back ? 0 : count - 1);
            for (NSInteger n = 0; n < count; n++) {
                i = (i + (back ? -1 : 1) + count) % count;
                NSButton *button = views[i];
                if ([button isKindOfClass:NSButton.class] && button.enabled) {
                    [menu highlight:button];
                    break;
                }
            }
            return;
        }
    }
    [super sendEvent:event];
}
@end

@interface AsbAgentOverlay()<WKScriptMessageHandler,WKNavigationDelegate>
@property(nonatomic,readwrite) BOOL blocksInput;
@end

@implementation AsbAgentOverlay {
    __weak NSView *_view;
    AsbOverlayWebView *_web;
    CAShapeLayer *_mask;
    AsbMacInput *_input;
    AsbMacInputStatus _status;
    NSTimer *_timer;
    NSMutableArray *_observers;
    unsigned _mouseButtons,_viewerButtons;
    NSRect _menu;
    uint64_t _identity;
    NSTimeInterval _pointerNext;
    BOOL _ready,_closed,_hovered,_updating;
}

- (instancetype)initWithView:(NSView *)view vmId:(uint64_t)identity
{
    self=[super init];if (!self) return nil;
    _view=view;_identity=identity;
    AsbMacHeadlessTarget target={0};
    if (asb_mac_target(identity,&target)) {
        _input=asb_mac_input_session(&target);asb_mac_channel_release(target.channel);
    }
    WKWebViewConfiguration *configuration=[WKWebViewConfiguration new];
    WKUserContentController *messages=[WKUserContentController new];
    NSString *bridge=@"window.chrome={webview:{postMessage:s=>window.webkit.messageHandlers.agentOverlay.postMessage(s),addEventListener:(name,fn)=>{if(name==='message')window.__asbOverlayMessage=data=>fn({data});}}};";
    [messages addUserScript:[[WKUserScript alloc] initWithSource:bridge injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES]];
    [messages addScriptMessageHandler:self name:@"agentOverlay"];
    configuration.userContentController=messages;
    _web=[[AsbOverlayWebView alloc] initWithFrame:view.bounds configuration:configuration];
    _web.inspectable=NO;
    _web.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;
    _web.underPageBackgroundColor=NSColor.clearColor;
    _web.wantsLayer=YES;_web.layer.opaque=NO;_web.layer.backgroundColor=NSColor.clearColor.CGColor;
    _web.layer.name=AsbAgentOverlayLayerName;
    if ([_web respondsToSelector:NSSelectorFromString(@"_setDrawsBackground:")]) {
        [_web setValue:@NO forKey:@"drawsBackground"];
    } else {
        NSLog(@"AppSandbox overlay: transparent WebKit backing is unavailable; using clipped rendering");
        _mask=[CAShapeLayer layer];_mask.fillColor=NSColor.blackColor.CGColor;
        _web.layer.mask=_mask;
    }
    _web.navigationDelegate=self;_web.hidden=YES;
    view.wantsLayer=YES;
    [view addSubview:_web positioned:NSWindowAbove relativeTo:nil];
    [_web setAccessibilityElement:NO];
    [_web setAccessibilityChildren:@[]];
    NSURL *directory=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"web" isDirectory:YES];
    [_web loadFileURL:[directory URLByAppendingPathComponent:@"agent-overlay.html"] allowingReadAccessToURL:directory];
    __weak AsbAgentOverlay *weakSelf=self;
    _timer=[NSTimer timerWithTimeInterval:0.05 repeats:YES block:^(NSTimer *timer) { (void)timer;[weakSelf refresh]; }];
    [[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
    _observers=[NSMutableArray array];
    NSNotificationCenter *nc=NSNotificationCenter.defaultCenter;
    for (NSNotificationName name in @[NSWindowDidResignKeyNotification,NSWindowWillCloseNotification]) {
        [_observers addObject:[nc addObserverForName:name object:view.window queue:nil usingBlock:^(NSNotification *note) {
            (void)note;[weakSelf cancelInput];
        }]];
    }
    [_observers addObject:[nc addObserverForName:NSApplicationDidResignActiveNotification object:NSApp queue:nil
        usingBlock:^(NSNotification *note) { (void)note;[weakSelf cancelInput]; }]];
    return self;
}

- (void)post:(NSDictionary *)message completion:(void (^)(void))completion
{
    if (_closed || !_ready) { if (completion) completion();return; }
    NSData *data=[NSJSONSerialization dataWithJSONObject:message options:0 error:nil];
    NSString *json=[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    [_web evaluateJavaScript:[NSString stringWithFormat:@"window.__asbOverlayMessage(%@)",json]
        completionHandler:^(id value,NSError *error) { (void)value;(void)error;if (completion) completion(); }];
}

- (void)cancelInput
{
    _hovered=NO;_mouseButtons=_viewerButtons=0;
    [self post:@{@"type":@"input",@"kind":@"cancel"} completion:nil];
}

- (void)refresh
{
    if (_closed) return;
    NSWindow *window = _view.window;
    if ([window isKindOfClass:AsbViewerWindow.class]) [(AsbViewerWindow *)window refreshViewerToolbar];
    if (!_input) {
        AsbMacHeadlessTarget target={0};
        if (asb_mac_target(_identity,&target)) {
            _input=asb_mac_input_session(&target);asb_mac_channel_release(target.channel);
        }
    }
    asb_mac_input_status(_input,&_status);
    self.blocksInput=!(_status.flags&ASB_STATUS_USER_HAS_CONTROL);
    BOOL finished=(_status.flags&ASB_STATUS_AGENT_FINISHED)!=0;
    BOOL active=(_status.flags&ASB_STATUS_AGENT_HAS_CONTROL)!=0;
    BOOL menu=!finished && (active || (_status.flags&ASB_STATUS_AGENT_WAITING));
    BOOL cursor=!finished && _status.x<=65535 && _status.y<=65535;
    _web.hidden=!_ready || !(menu || cursor);
    if (!menu && _hovered) [self cancelInput];
    if (_updating || !_ready) return;
    NSSize bounds=_view.bounds.size;double x=0,y=0;
    if (cursor) {
        double width=_status.width?:bounds.width,height=_status.height?:bounds.height;
        double scale=fmin(bounds.width/width,bounds.height/height);
        x=(bounds.width-width*scale)/2+_status.x/65535.0*width*scale;
        y=(bounds.height-height*scale)/2+_status.y/65535.0*height*scale;
    }
    NSDictionary *context=@{@"identity":@(_status.identity),@"vendor":@(_status.vendor),
        @"model":@(_status.model),@"purpose":@(_status.purpose)};
    _updating=YES;__weak AsbAgentOverlay *weakSelf=self;
    [self post:@{@"active":@(active),@"menu":@(menu),@"showCursor":@(cursor),@"x":@(x),@"y":@(y),@"context":context}
        completion:^{ AsbAgentOverlay *strongSelf=weakSelf;if (strongSelf) strongSelf->_updating=NO; }];
}

- (BOOL)handleViewerMouseEvent:(NSEvent *)event
{
    NSView *view=_view;NSWindow *window=view.window;
    if (_closed || !window || event.window!=window) return NO;
    asb_mac_input_status(_input,&_status);
    self.blocksInput=!(_status.flags&ASB_STATUS_USER_HAS_CONTROL);
    BOOL key=event.type==NSEventTypeKeyDown || event.type==NSEventTypeKeyUp || event.type==NSEventTypeFlagsChanged;
    if (key) return NO;
    NSPoint point=[view convertPoint:event.locationInWindow fromView:nil];
    BOOL inside=NSPointInRect(point,view.bounds);
    BOOL menu=!(_status.flags&ASB_STATUS_AGENT_FINISHED) &&
        (_status.flags&(ASB_STATUS_AGENT_HAS_CONTROL|ASB_STATUS_AGENT_WAITING));
    BOOL moving=event.type==NSEventTypeMouseMoved || event.type==NSEventTypeLeftMouseDragged ||
        event.type==NSEventTypeRightMouseDragged || event.type==NSEventTypeOtherMouseDragged;
    if (menu && moving && event.timestamp>=_pointerNext) {
        _pointerNext=event.timestamp+0.05;
        [self post:@{@"type":@"pointer_activity"} completion:nil];
    }
    BOOL down=event.type==NSEventTypeLeftMouseDown || event.type==NSEventTypeRightMouseDown || event.type==NSEventTypeOtherMouseDown;
    BOOL up=event.type==NSEventTypeLeftMouseUp || event.type==NSEventTypeRightMouseUp || event.type==NSEventTypeOtherMouseUp;
    unsigned button=(unsigned)event.buttonNumber;
    unsigned bit=(down || up) && button<32?1u<<button:0;
    if (_viewerButtons) {
        if (up) _viewerButtons&=~bit;
        return self.blocksInput;
    }
    BOOL ownedUp=up && (_mouseButtons&bit);
    if (up) _mouseButtons&=~bit;
    double x=point.x,y=view.isFlipped?point.y:NSHeight(view.bounds)-point.y;
    BOOL hit=inside && menu && _ready && NSPointInRect(NSMakePoint(x,y),_menu);
    if (hit) {
        NSString *kind=@"move";
        if (up && !ownedUp) return self.blocksInput;
        if (down) _mouseButtons|=bit;
        if (down) kind=@"down";else if (up) kind=@"up";
        else if (event.type==NSEventTypeScrollWheel) kind=@"wheel";
        [self post:@{@"type":@"input",@"kind":kind,@"x":@(x),@"y":@(y),@"button":@(event.buttonNumber),
            @"delta":@(event.type==NSEventTypeScrollWheel?event.scrollingDeltaY:0)} completion:nil];
        _hovered=YES;return YES;
    }
    if (_hovered) { [self post:@{@"type":@"input",@"kind":@"leave"} completion:nil];_hovered=NO; }
    if (ownedUp || _mouseButtons) return YES;
    if (!inside) return NO;
    if (self.blocksInput) return YES;
    if (down) _viewerButtons|=bit;
    return NO;
}

- (CGAffineTransform)cssTransform
{
    NSPoint origin=NSMakePoint(0,_web.isFlipped?0:NSHeight(_web.bounds));
    NSPoint x=[_web convertPointToLayer:NSMakePoint(1,origin.y)];
    NSPoint y=[_web convertPointToLayer:NSMakePoint(0,origin.y+(_web.isFlipped?1:-1))];
    origin=[_web convertPointToLayer:origin];
    return CGAffineTransformMake(x.x-origin.x,x.y-origin.y,y.x-origin.x,y.y-origin.y,origin.x,origin.y);
}

- (void)maskLayout:(NSDictionary *)layout
{
    if (!_mask) return;
    CGMutablePathRef shapes=CGPathCreateMutable();CGAffineTransform transform=[self cssTransform];
    CGPathAddRoundedRect(shapes,&transform,NSRectToCGRect(_menu),6,6);
    if ([layout[@"cursor"] boolValue]) {
        NSString *source=layout[@"cursorPath"];
        if ([source isKindOfClass:NSString.class] && source.length<512) {
            NSScanner *scanner=[NSScanner scannerWithString:source];CGMutablePathRef cursor=CGPathCreateMutable();
            while (!scanner.isAtEnd) {
                NSString *command=nil;double x,y;
                if (![scanner scanCharactersFromSet:NSCharacterSet.letterCharacterSet intoString:&command]) break;
                if ([command isEqualToString:@"Z"]) { CGPathCloseSubpath(cursor);continue; }
                if (!([command isEqualToString:@"M"] || [command isEqualToString:@"L"]) ||
                    ![scanner scanDouble:&x] || ![scanner scanDouble:&y] || !isfinite(x) || !isfinite(y)) break;
                x+=[layout[@"cx"] doubleValue];y+=[layout[@"cy"] doubleValue];
                if ([command isEqualToString:@"M"]) CGPathMoveToPoint(cursor,&transform,x,y);
                else CGPathAddLineToPoint(cursor,&transform,x,y);
            }
            CGPathAddPath(shapes,NULL,cursor);
            CGPathRef outline=CGPathCreateCopyByStrokingPath(cursor,NULL,2,kCGLineCapRound,kCGLineJoinRound,1);
            if (outline) { CGPathAddPath(shapes,NULL,outline);CGPathRelease(outline); }
            CGPathRelease(cursor);
        }
        NSDictionary *label=layout[@"label"];
        if ([label isKindOfClass:NSDictionary.class]) {
            CGRect rectangle=CGRectMake([label[@"x"] doubleValue],[label[@"y"] doubleValue],
                [label[@"width"] doubleValue],[label[@"height"] doubleValue]);
            CGPathAddRoundedRect(shapes,&transform,rectangle,4,4);
        }
    }
    [CATransaction begin];[CATransaction setDisableActions:YES];
    _mask.frame=_web.layer.bounds;_mask.path=shapes;
    [CATransaction commit];CGPathRelease(shapes);
}

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message
{
    (void)controller;
    if (_closed || !message.frameInfo.mainFrame || ![message.body isKindOfClass:NSString.class]) return;
    NSString *command=message.body;
    if ([command isEqualToString:@"ready"]) { _ready=YES;[self refresh];return; }
    if ([command hasPrefix:@"layout:"]) {
        NSData *bytes=[[command substringFromIndex:7] dataUsingEncoding:NSUTF8StringEncoding];
        NSDictionary *layout=[NSJSONSerialization JSONObjectWithData:bytes options:0 error:nil];
        if (![layout isKindOfClass:NSDictionary.class]) return;
        NSRect rectangle=NSMakeRect([layout[@"x"] doubleValue],[layout[@"y"] doubleValue],
            [layout[@"width"] doubleValue],[layout[@"height"] doubleValue]);
        if (NSMinX(rectangle)>=0 && NSMinY(rectangle)>=0 && NSMaxX(rectangle)<=NSWidth(_view.bounds)+2 &&
            NSMaxY(rectangle)<=NSHeight(_view.bounds)+2) { _menu=rectangle;[self maskLayout:layout]; }
        return;
    }
    uint32_t control=[command isEqualToString:@"take_control"]?ASB_INPUT_USER_REVOKE:
        [command isEqualToString:@"return_control"]?ASB_INPUT_USER_GRANT:
        [command isEqualToString:@"stop_agent"]?ASB_INPUT_USER_CANCEL:0;
    asb_mac_input_status(_input,&_status);
    BOOL unfinished=!(_status.flags&ASB_STATUS_AGENT_FINISHED);
    BOOL active=(_status.flags&ASB_STATUS_AGENT_HAS_CONTROL)!=0;
    BOOL waiting=(_status.flags&ASB_STATUS_AGENT_WAITING)!=0;
    if (!unfinished || !_status.work_id || !control ||
        (control==ASB_INPUT_USER_GRANT && !waiting) || (control==ASB_INPUT_USER_REVOKE && !active)) return;
    if (control==ASB_INPUT_USER_GRANT && self.prepareForAgentInput) self.prepareForAgentInput();
    asb_mac_input_control(_input,control,_status.work_id);[self refresh];
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler
{
    (void)webView;
    decisionHandler(action.request.URL.isFileURL?WKNavigationActionPolicyAllow:WKNavigationActionPolicyCancel);
}

- (void)invalidate
{
    if (_closed) return;_closed=YES;
    [_timer invalidate];_timer=nil;
    for (id observer in _observers) [NSNotificationCenter.defaultCenter removeObserver:observer];
    _observers=nil;
    [_web.configuration.userContentController removeScriptMessageHandlerForName:@"agentOverlay"];
    _web.navigationDelegate=nil;[_web removeFromSuperview];_web=nil;
    asb_mac_input_release(_input);_input=NULL;
}

- (void)dealloc { [self invalidate]; }
@end
