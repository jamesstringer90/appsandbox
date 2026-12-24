#import "MainWindowController.h"
#import "ui.h"
#import "AppDelegate.h"
#import "agent_overlay.h"
#import "asb_core_mac.h"

static CGRect skydiveOverlay(pid_t pid, CGRect screen) {
    NSArray *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    CGRect overlay = CGRectZero;
    BOOL animating = NO;
    for (NSDictionary *window in windows) {
        if ([window[(id)kCGWindowOwnerPID] intValue] != pid ||
            [window[(id)kCGWindowLayer] intValue] != 104 ||
            [window[(id)kCGWindowAlpha] doubleValue] <= 0) continue;
        CGRect frame;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)window[(id)kCGWindowBounds], &frame)) continue;
        if (frame.size.height > screen.size.height && CGRectContainsPoint(frame, CGPointMake(CGRectGetMidX(screen), CGRectGetMinY(screen))))
            animating = YES;
        if (frame.size.width < 300 || frame.size.height < 80 || frame.size.height > 240 ||
            fabs(CGRectGetMidX(frame) - CGRectGetMidX(screen)) > 24 ||
            fabs(CGRectGetMinY(frame) - CGRectGetMinY(screen)) > 48) continue;
        if (frame.size.width > overlay.size.width) overlay = frame;
    }
    if (CGRectIsEmpty(overlay)) return animating ? CGRectNull : CGRectZero;
    return CGRectInset(overlay, (overlay.size.width - 264) / 2, 32);
}

@implementation MainWindowController {
    NSDictionary *_grid;
    AsbVmId _focusViewer;
    CGFloat _rowsHeight;
    CGFloat _maxRowsHeight;
    CGFloat _userRowsHeight;
    CGFloat _dialogHeight;
    CGFloat _beforeDialogHeight;
    NSSize _gridSize;
    CGFloat _listWidth;
    NSRect _gridReturnFrame;
    BOOL _transitioning;
    BOOL _enteredForGrid;
    BOOL _exitAfterEntry;
    NSNumber *_gridDestination;
    NSTimer *_overlayTimer;
    BOOL _checkingOverlay;
    NSInteger _overlayMisses;
    CGRect _overlay;
}

- (instancetype)init {
    NSRect frame = NSMakeRect(0, 0, 1280, 800);
    NSUInteger style = NSWindowStyleMaskTitled
                     | NSWindowStyleMaskClosable
                     | NSWindowStyleMaskMiniaturizable
                     | NSWindowStyleMaskResizable;
    NSWindow *window = [[NSWindow alloc] initWithContentRect:frame
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    window.title = @"App Sandbox";
    window.releasedWhenClosed = NO;
    window.contentMinSize = NSMakeSize(640, 240);
    [window center];

    self = [super initWithWindow:window];
    if (!self) return nil;

    _gridSize = frame.size;
    window.delegate = self;
    window.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;

    WKWebViewConfiguration *config = [[WKWebViewConfiguration alloc] init];
    [config.userContentController addScriptMessageHandler:self name:@"host"];

    self.webView = [[WKWebView alloc] initWithFrame:frame configuration:config];
    self.webView.wantsLayer = YES;
    self.webView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.webView.navigationDelegate = self;
    window.contentView = self.webView;

    ui_set_webview(self.webView);
    for (NSNotificationName name in @[NSWindowDidEndSheetNotification, NSWindowDidEnterFullScreenNotification,
                                      NSWindowDidExitFullScreenNotification])
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(viewerTransitionEnded:) name:name object:nil];

    NSString *resourcePath = [[NSBundle mainBundle] pathForResource:@"index"
                                                             ofType:@"html"
                                                        inDirectory:@"web"];
    if (resourcePath) {
        NSURL *url = [NSURL fileURLWithPath:resourcePath];
        NSURL *baseURL = [url URLByDeletingLastPathComponent];
        [self.webView loadFileURL:url allowingReadAccessToURL:baseURL];
    } else {
        NSString *html = @"<html><body style='font-family:sans-serif;padding:40px'>"
                         @"<h2>web/ resources not found in bundle</h2>"
                         @"<p>Add the <code>web/</code> folder to the target's "
                         @"Copy Bundle Resources build phase.</p></body></html>";
        [self.webView loadHTMLString:html baseURL:nil];
    }
    return self;
}

- (void)userContentController:(WKUserContentController *)userContentController
      didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)userContentController;
    if ([message.body isKindOfClass:[NSString class]]) {
        ui_handle_message((NSString *)message.body);
    }
}

- (void)fitWindow {
    NSWindow *window = self.window;
    if (_transitioning || window.inLiveResize || (window.styleMask & NSWindowStyleMaskFullScreen)) return;
    CGFloat height = _grid ? _gridSize.height : _rowsHeight;
    if (!_grid && _maxRowsHeight && _userRowsHeight) height = MIN(_userRowsHeight, _maxRowsHeight);
    height = MAX(height, _dialogHeight);
    if (height <= 0 || !window.screen) return;
    NSRect frame = window.frame;
    NSRect area = window.screen.visibleFrame;
    NSRect content = self.webView.bounds;
    if (_grid) content.size.width = _gridSize.width;
    else if (_listWidth) {
        content.size.width = _listWidth;
        _listWidth = 0;
    }
    if (_dialogHeight) height = MAX(height, _beforeDialogHeight);
    content.size.height = MAX(window.contentMinSize.height, height);
    NSRect target = [window frameRectForContentRect:content];
    CGFloat width = MIN(NSWidth(area), NSWidth(target));
    CGFloat h = MIN(NSHeight(area), NSHeight(target));
    frame.origin.y = NSMaxY(frame) - h;
    frame.size = NSMakeSize(width, h);
    if (NSEqualRects(window.frame, frame)) return;
    [window setFrame:frame display:YES];
}

- (void)setDialogHeight:(CGFloat)height {
    NSWindow *window = self.window;
    if (height > 0) {
        if (_transitioning || (window.styleMask & NSWindowStyleMaskFullScreen)) return;
        if (!_dialogHeight) _beforeDialogHeight = NSHeight(self.webView.bounds);
        _dialogHeight = height;
        [self fitWindow];
    } else if (_dialogHeight) {
        _dialogHeight = 0;
        [self fitWindow];
    }
}

- (void)setRowsHeight:(CGFloat)height maximum:(CGFloat)maximum {
    if (_grid || height <= 0) return;
    _rowsHeight = height;
    _maxRowsHeight = maximum > height ? maximum : 0;
    if (!self.window.isZoomed) [self fitWindow];
}

- (NSSize)windowWillResize:(NSWindow *)window toSize:(NSSize)size {
    if (window.inLiveResize && !_grid && !_dialogHeight && _rowsHeight && !_transitioning &&
        !(window.styleMask & NSWindowStyleMaskFullScreen)) {
        if (_maxRowsHeight) {
            NSRect content = [window contentRectForFrameRect:window.frame];
            size.height = MIN(size.height, _maxRowsHeight + NSHeight(window.frame) - NSHeight(content));
        } else {
            size.height = NSHeight(window.frame);
        }
    }
    return size;
}

- (void)windowDidEndLiveResize:(NSNotification *)notification {
    if (_transitioning || _dialogHeight || (self.window.styleMask & NSWindowStyleMaskFullScreen)) return;
    if (_grid) _gridSize = self.webView.bounds.size;
    else if (!self.window.isZoomed) {
        if (_maxRowsHeight) _userRowsHeight = NSHeight(self.webView.bounds);
        [self fitWindow];
    }
}

- (void)updateOverlay:(CGRect)overlay {
    if (CGRectIsEmpty(overlay)) {
        if (!CGRectIsEmpty(_overlay) && ++_overlayMisses < (CGRectIsNull(overlay) ? 5 : 2)) return;
        overlay = CGRectZero;
    }
    _overlayMisses = 0;
    if (!CGRectIsEmpty(overlay)) {
        NSRect view = [self.window convertRectToScreen:[self.webView convertRect:self.webView.bounds toView:nil]];
        overlay = CGRectOffset(overlay, -NSMinX(view), NSMaxY(view) - NSMaxY(NSScreen.screens.firstObject.frame));
        if (!CGRectIntersectsRect(overlay, self.webView.bounds)) overlay = CGRectZero;
    }
    if (CGRectEqualToRect(_overlay, overlay)) return;
    _overlay = overlay;
    ui_post_message(@{@"type": @"gridOverlay",
                      @"left": @(round(CGRectGetMinX(overlay))), @"top": @(round(CGRectGetMinY(overlay))),
                      @"right": @(round(CGRectGetMaxX(overlay))), @"bottom": @(round(CGRectGetMaxY(overlay)))});
}

- (void)checkOverlay {
    if (_checkingOverlay || _transitioning || !(self.window.occlusionState & NSWindowOcclusionStateVisible)) return;
    NSRunningApplication *app = [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.openai.sky.dive"].firstObject;
    NSScreen *screen = self.window.screen;
    if (!app || !screen) {
        [self updateOverlay:CGRectZero];
        return;
    }
    pid_t pid = app.processIdentifier;
    CGRect display = CGDisplayBounds([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue]);
    NSTimer *timer = _overlayTimer;
    _checkingOverlay = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        CGRect overlay = skydiveOverlay(pid, display);
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_checkingOverlay = NO;
            if (timer == self->_overlayTimer && !self->_transitioning && [screen isEqual:self.window.screen])
                [self updateOverlay:overlay];
        });
    });
}

- (void)stopOverlayTimer {
    [_overlayTimer invalidate];
    _overlayTimer = nil;
    _overlayMisses = 0;
    _overlay = CGRectZero;
}

- (NSRect)gridScreenRect:(NSDictionary *)rect {
    if (![rect isKindOfClass:NSDictionary.class] ||
        ![rect[@"left"] isKindOfClass:NSNumber.class] || ![rect[@"right"] isKindOfClass:NSNumber.class] ||
        ![rect[@"top"] isKindOfClass:NSNumber.class] || ![rect[@"bottom"] isKindOfClass:NSNumber.class]) return NSZeroRect;
    CGFloat width = [_grid[@"width"] doubleValue], height = [_grid[@"height"] doubleValue];
    CGFloat left = [rect[@"left"] doubleValue], top = [rect[@"top"] doubleValue];
    CGFloat right = [rect[@"right"] doubleValue], bottom = [rect[@"bottom"] doubleValue];
    if (left < 0 || top < 0 || right > width || bottom > height || right <= left || bottom <= top) return NSZeroRect;
    NSRect bounds = self.webView.bounds;
    CGFloat sx = bounds.size.width / width, sy = bounds.size.height / height;
    CGFloat y = self.webView.isFlipped ? top : height - bottom;
    NSRect frame = NSMakeRect(left * sx, y * sy, (right - left) * sx, (bottom - top) * sy);
    return [self.window convertRectToScreen:[self.webView convertRect:frame toView:nil]];
}

- (void)viewerTransitionEnded:(NSNotification *)notification {
    if (_grid && [notification.object isKindOfClass:AsbViewerWindow.class])
        dispatch_async(dispatch_get_main_queue(), ^{ [self layoutViewers]; });
}

- (void)focusGridViewer:(AsbVmId)vmId {
    [(AppDelegate *)NSApp.delegate showMainWindow:nil];
    _focusViewer = vmId;
    char identity[ASB_VM_ID_TEXT_SIZE];
    asb_vm_id_format(vmId, identity);
    ui_post_message(@{@"type": @"gridOpen", @"vmId": @(identity)});
}

- (void)layoutViewers {
    if (!_grid || _transitioning || [_grid[@"width"] doubleValue] <= 0 || [_grid[@"height"] doubleValue] <= 0) return;
    if (_focusViewer) {
        AsbVmMac *target = asb_mac_vm_find_by_id(_focusViewer);
        if (!target || !target->running) _focusViewer = 0;
    }
    NSRect panel = [self gridScreenRect:_grid[@"panel"]];
    BOOL covered = [_grid[@"covered"] boolValue];
    BOOL hide = covered && NSIsEmptyRect(panel);
    AsbVmId dragVmId = 0;
    for (NSDictionary *pane in _grid[@"panes"]) {
        if (![pane isKindOfClass:NSDictionary.class] || ![pane[@"vmId"] isKindOfClass:NSString.class]) continue;
        AsbVmId vmId = asb_vm_id_parse([pane[@"vmId"] UTF8String]);
        NSRect frame = hide ? NSZeroRect : [self gridScreenRect:pane];
        if (!covered && !NSIsEmptyRect(frame) && [pane[@"vmId"] isEqual:_grid[@"dragVmId"]])
            dragVmId = vmId;
        asb_mac_place_display(vmId, frame);
    }
    for (NSWindow *child in self.window.childWindows) {
        if (![child isKindOfClass:AsbViewerWindow.class]) continue;
        AsbViewerWindow *viewer = (AsbViewerWindow *)child;
        [viewer setGridPanelRect:panel dragVmId:dragVmId];
        if (_focusViewer && _focusViewer == viewer.vmId && viewer.visible && !covered) {
            _focusViewer = 0;
            [viewer makeKeyWindow];
        }
    }
}

- (NSArray<NSDictionary *> *)hostMonitors {
    NSArray<NSScreen *> *screens = NSScreen.screens;
    NSMutableArray *monitors = [NSMutableArray arrayWithCapacity:screens.count];
    NSScreen *primary = screens.firstObject;
    BOOL fullscreen = _grid && !_transitioning && self.window.isVisible &&
        (self.window.styleMask & NSWindowStyleMaskFullScreen);
    for (NSScreen *screen in screens) {
        NSRect frame = screen.frame;
        [monitors addObject:@{
            @"id": [screen.deviceDescription[@"NSScreenNumber"] stringValue],
            @"name": screen.localizedName,
            @"primary": screen == primary ? @YES : @NO,
            @"x": @(NSMinX(frame) - NSMinX(primary.frame)),
            @"y": @(NSMaxY(primary.frame) - NSMaxY(frame)),
            @"width": @(NSWidth(frame)), @"height": @(NSHeight(frame)),
            @"gridFullscreen": fullscreen && [screen isEqual:self.window.screen] ? @YES : @NO
        }];
    }
    return monitors;
}

- (NSScreen *)screenForMonitorId:(NSString *)monitorId {
    for (NSScreen *screen in NSScreen.screens)
        if ([monitorId isEqual:[screen.deviceDescription[@"NSScreenNumber"] stringValue]]) return screen;
    return nil;
}

- (BOOL)placeGridOnScreen:(NSScreen *)screen {
    if (_transitioning || _gridDestination) return NO;
    NSWindow *window = self.window;
    [(AppDelegate *)NSApp.delegate showMainWindow:nil];
    if (screen && ![window.screen isEqual:screen]) {
        if (window.styleMask & NSWindowStyleMaskFullScreen) {
            _gridDestination = screen.deviceDescription[@"NSScreenNumber"];
            _transitioning = YES;
            [window toggleFullScreen:nil];
            return YES;
        }
        NSRect area = screen.visibleFrame;
        NSRect original = window.frame;
        NSRect frame = original;
        frame.size.width = MIN(NSWidth(frame), NSWidth(area));
        frame.size.height = MIN(NSHeight(frame), NSHeight(area));
        frame.origin.x = NSMidX(area) - NSWidth(frame) / 2;
        frame.origin.y = NSMidY(area) - NSHeight(frame) / 2;
        [window setFrame:frame display:YES];
        if (![window.screen isEqual:screen]) {
            [window setFrame:original display:YES];
            return NO;
        }
        if (NSIsEmptyRect(_gridReturnFrame)) _gridReturnFrame = original;
    }
    if ((screen != nil) != ((window.styleMask & NSWindowStyleMaskFullScreen) != 0))
        [self toggleGridFullscreen];
    return YES;
}

- (BOOL)showGridOnScreen:(NSScreen *)screen expandedVmId:(NSString *)vmId {
    CGFloat listWidth = NSWidth(self.webView.bounds);
    BOOL windowed = !(self.window.styleMask & NSWindowStyleMaskFullScreen);
    if (![self placeGridOnScreen:screen]) return NO;
    if (!_grid && windowed) _listWidth = listWidth;
    ui_post_message(@{@"type": @"gridOpen", @"expandedVmId": vmId ?: @"all"});
    return YES;
}

- (void)toggleGridFullscreen {
    if (_transitioning) return;
    _enteredForGrid = !(self.window.styleMask & NSWindowStyleMaskFullScreen);
    _transitioning = YES;
    [self.window toggleFullScreen:nil];
}

- (void)updateGridWindowState {
    if (!_transitioning && !(self.window.styleMask & NSWindowStyleMaskFullScreen) && !NSIsEmptyRect(_gridReturnFrame)) {
        if (!NSEqualRects(self.window.frame, _gridReturnFrame))
            [self.window setFrame:_gridReturnFrame display:YES];
        _gridReturnFrame = NSZeroRect;
    }
    [self fitWindow];
    ui_post_message(@{@"type": @"gridWindowState", @"fullscreen": @((self.window.styleMask & NSWindowStyleMaskFullScreen) != 0)});
    [self layoutViewers];
}

- (NSDictionary *)viewerGrid {
    return _grid;
}

- (void)setViewerGrid:(NSDictionary *)message {
    if (![message[@"active"] isKindOfClass:NSNumber.class]) return;
    if (![message[@"active"] boolValue]) {
        _gridDestination = nil;
        if (!_grid) return;
        [self closeViewerGrid];
        if (_enteredForGrid && _transitioning) _exitAfterEntry = YES;
        else if (_enteredForGrid) [self toggleGridFullscreen];
        else [self fitWindow];
        return;
    }
    if (![message[@"panes"] isKindOfClass:NSArray.class] || [message[@"panes"] count] > ASB_MAX_VMS ||
        ![message[@"width"] isKindOfClass:NSNumber.class] || ![message[@"height"] isKindOfClass:NSNumber.class] ||
        ![message[@"covered"] isKindOfClass:NSNumber.class]) return;
    _exitAfterEntry = NO;
    BOOL entering = !_grid;
    _grid = message;
    if (entering) {
        asb_mac_set_grid_host(self.window);
        [self fitWindow];
        __weak typeof(self) weakSelf = self;
        _overlayTimer = [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer) {
            [weakSelf checkOverlay];
            for (NSWindow *child in weakSelf.window.childWindows) {
                if (![child isKindOfClass:AsbViewerWindow.class]) continue;
                AsbViewerWindow *viewer = (AsbViewerWindow *)child;
                uint32_t state = viewer.sharingState;
                if (viewer.lastGridOptions == state) continue;
                viewer.lastGridOptions = state;
                char identity[ASB_VM_ID_TEXT_SIZE];
                asb_vm_id_format(viewer.vmId, identity);
                ui_post_message(@{@"type": @"gridOptions", @"vmId": @(identity),
                                  @"enabled": @(state & 0xffff), @"checked": @(state >> 16)});
            }
        }];
        _overlayTimer.tolerance = 0.025;
        [self checkOverlay];
    }
    [self layoutViewers];
}

- (NSApplicationPresentationOptions)window:(NSWindow *)window
    willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)options {
    return (options & ~NSApplicationPresentationAutoHideDock) | NSApplicationPresentationHideDock;
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification {
    if (NSIsEmptyRect(_gridReturnFrame)) _gridReturnFrame = self.window.frame;
    _transitioning = YES;
}

- (void)windowDidEnterFullScreen:(NSNotification *)notification {
    _transitioning = NO;
    if (_exitAfterEntry) {
        _exitAfterEntry = NO;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_enteredForGrid && !self->_grid) [self toggleGridFullscreen];
            else [self updateGridWindowState];
        });
        return;
    }
    [self updateGridWindowState];
}

- (void)closeViewerGrid {
    _gridDestination = nil;
    _focusViewer = 0;
    _grid = nil;
    [self stopOverlayTimer];
    asb_mac_set_grid_host(nil);
}

- (void)windowWillExitFullScreen:(NSNotification *)notification {
    _transitioning = YES;
    _enteredForGrid = NO;
}

- (void)windowDidExitFullScreen:(NSNotification *)notification {
    if (_gridDestination) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_transitioning = NO;
            NSScreen *screen = [self screenForMonitorId:self->_gridDestination.stringValue];
            self->_gridDestination = nil;
            if (!screen || ![self placeGridOnScreen:screen]) [self updateGridWindowState];
        });
        return;
    }
    _transitioning = NO;
    [self updateGridWindowState];
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    _exitAfterEntry = NO;
    _transitioning = NO;
    _enteredForGrid = NO;
    [self updateGridWindowState];
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)window {
    _gridDestination = nil;
    _transitioning = NO;
    [self updateGridWindowState];
}

- (void)windowWillClose:(NSNotification *)notification {
    _exitAfterEntry = NO;
    _enteredForGrid = NO;
    if (!_grid) return;
    [self closeViewerGrid];
    [self fitWindow];
    ui_post_message(@{@"type": @"gridClosed"});
}

@end
