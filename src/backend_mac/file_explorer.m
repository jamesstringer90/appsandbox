#import "file_explorer.h"
#import <WebKit/WebKit.h>
#import "asb_core_mac.h"

@interface AsbFileExplorerWindow : NSWindow
@end

@implementation AsbFileExplorerWindow
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if ((event.modifierFlags & (NSEventModifierFlagCommand|NSEventModifierFlagControl|NSEventModifierFlagOption|NSEventModifierFlagShift))==NSEventModifierFlagCommand) {
        NSString *key=event.charactersIgnoringModifiers.lowercaseString;
        SEL action=[key isEqualToString:@"c"]?@selector(copy:):[key isEqualToString:@"x"]?@selector(cut:):[key isEqualToString:@"v"]?@selector(paste:):NULL;
        if (action && [NSApp sendAction:action to:nil from:self]) return YES;
    }
    return [super performKeyEquivalent:event];
}
@end

@interface AsbFileExplorer : NSObject <WKScriptMessageHandler,WKNavigationDelegate,NSWindowDelegate>
@property(nonatomic,weak) NSWindow *owner;
@property(nonatomic,strong) NSWindow *window;
@property(nonatomic,strong) WKWebView *web;
@property(nonatomic,strong) NSURL *page;
@property(nonatomic) uint64_t identity;
@property(nonatomic) BOOL closed;
@property(nonatomic,strong) id ownerCloseObserver;
- (void)close;
@end

@implementation AsbFileExplorer
- (BOOL)isPageURL:(NSURL *)url {
    return url.isFileURL && [url.URLByResolvingSymlinksInPath.URLByStandardizingPath.path isEqualToString:self.page.path];
}
- (void)showLoadError:(NSString *)detail {
    if (self.closed) return;
    NSLog(@"File transfer: %@",detail);
    NSWindow *owner=self.owner;
    [self close];
    if (!owner.isVisible) return;
    dispatch_async(dispatch_get_main_queue(),^{
        NSAlert *alert=[NSAlert new];
        alert.alertStyle=NSAlertStyleWarning;
        alert.messageText=@"Could not open file transfer";
        alert.informativeText=detail;
        [alert beginSheetModalForWindow:owner completionHandler:nil];
    });
}
- (void)post:(NSDictionary *)message {
    if (self.closed) return;
    NSData *data=[NSJSONSerialization dataWithJSONObject:message options:0 error:nil];
    if (!data) return;
    NSString *json=[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    [self.web evaluateJavaScript:[NSString stringWithFormat:@"window.onHostMessage && window.onHostMessage(%@); true;",json] completionHandler:^(id value,NSError *error) {
        (void)value;
        if (error && !self.closed) NSLog(@"File transfer: could not deliver WebKit message: %@",error.localizedDescription);
    }];
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)controller;
    if (self.closed || !message.frameInfo.isMainFrame || ![self isPageURL:message.frameInfo.request.URL] || ![message.body isKindOfClass:NSString.class]) return;
    NSString *requestBody=message.body;
    NSDictionary *body=[NSJSONSerialization JSONObjectWithData:[requestBody dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    if (![body isKindOfClass:NSDictionary.class]) return;
    NSString *operation=body[@"action"];
    if (![operation isKindOfClass:NSString.class]) return;
    if ([operation isEqualToString:@"close"]) { [self close];return; }
    if ([operation isEqualToString:@"uiReady"]) { [self post:@{@"type":@"ready",@"maxBatchItems":@(ASB_FILE_BATCH_MAX)}];return; }
    if (![@[@"file_list",@"file_transfer_start",@"file_transfer_batch",@"file_transfer_list",@"file_transfer_status",@"file_transfer_cancel",@"file_transfer_clear"] containsObject:operation]) return;
    id requestId=body[@"requestId"];if (![requestId isKindOfClass:NSNumber.class]) return;
    AsbFilesTarget target={0};target.id=self.identity;
    AsbVmMac *vm=asb_mac_vm_find_by_id(self.identity);
    BOOL passive=[@[@"file_transfer_list",@"file_transfer_status",@"file_transfer_cancel",@"file_transfer_clear"] containsObject:operation];
    if (!vm || (!passive && (!vm->running || vm->shutting_down || !asb_mac_target(self.identity,&target)))) {
        [self post:@{@"type":@"result",@"requestId":requestId,@"error":@"The VM is not running."}];return;
    }
    __weak AsbFileExplorer *weakSelf=self;
    [NSThread detachNewThreadWithBlock:^{
        @autoreleasepool {
            id response=nil;uint32_t error=asb_mac_file_execute(&target,operation.UTF8String,requestBody.UTF8String,0,&response);
            asb_mac_channel_release(target.channel);
            dispatch_async(dispatch_get_main_queue(),^{
                [weakSelf post:@{@"type":@"result",@"requestId":requestId,@"errorCode":@(error),@"error":@(asb_file_error(error)),@"result":response ?: @{} }];
            });
        }
    }];
}
- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))handler {
    (void)webView;BOOL allowed=[self isPageURL:action.request.URL];
    if (!allowed) NSLog(@"File transfer: rejected navigation to %@",action.request.URL);
    handler(allowed?WKNavigationActionPolicyAllow:WKNavigationActionPolicyCancel);
}
- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    (void)webView;(void)navigation;[self showLoadError:error.localizedDescription];
}
- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    (void)webView;(void)navigation;[self showLoadError:error.localizedDescription];
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    (void)webView;[self showLoadError:@"The file transfer interface stopped unexpectedly. Open it again to retry."];
}
- (BOOL)windowShouldClose:(NSWindow *)sender { (void)sender;[self close];return NO; }
- (void)close {
    if (self.closed) return;self.closed=YES;
    if (self.ownerCloseObserver) [NSNotificationCenter.defaultCenter removeObserver:self.ownerCloseObserver];
    self.ownerCloseObserver=nil;
    WKWebView *web=self.web;
    self.window.delegate=nil;self.web.navigationDelegate=nil;
    [self.window close];
    [web.configuration.userContentController removeScriptMessageHandlerForName:@"host"];
}
@end

void asb_mac_close_file_explorers(void)
{
    for (NSWindow *window in NSApp.windows) {
        id delegate=window.delegate;
        if ([delegate isKindOfClass:AsbFileExplorer.class]) [delegate close];
    }
}

void asb_mac_open_file_explorer(NSWindow *viewer,uint64_t identity)
{
    if (!viewer || viewer.attachedSheet || !identity) return;
    for (NSWindow *window in NSApp.windows) {
        id delegate=window.delegate;
        if ([delegate isKindOfClass:AsbFileExplorer.class] && ((AsbFileExplorer *)delegate).owner==viewer) { [window makeKeyAndOrderFront:nil];return; }
    }
    AsbVmMac *vm=asb_mac_vm_find_by_id(identity);
    if (!vm) return;
    NSURL *page=[NSBundle.mainBundle URLForResource:@"file-explorer" withExtension:@"html" subdirectory:@"web"];
    if (!page) {
        NSAlert *alert=[NSAlert new];
        alert.alertStyle=NSAlertStyleWarning;
        alert.messageText=@"Could not open file transfer";
        alert.informativeText=@"The file transfer interface is missing from the application bundle.";
        [alert beginSheetModalForWindow:viewer completionHandler:nil];
        return;
    }
    page=page.URLByResolvingSymlinksInPath.URLByStandardizingPath;
    NSURL *directory=page.URLByDeletingLastPathComponent;
    NSWindowStyleMask style=NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskResizable;
    NSRect outer=NSMakeRect(0,0,viewer.frame.size.width*.9,viewer.frame.size.height*.9);
    NSScreen *screen=viewer.screen ?: NSScreen.mainScreen;
    if (screen) {
        NSRect work=screen.visibleFrame;
        outer.size.width=MIN(outer.size.width,work.size.width);
        outer.size.height=MIN(outer.size.height,work.size.height);
    }
    outer.origin=NSMakePoint(NSMidX(viewer.frame)-outer.size.width/2,NSMidY(viewer.frame)-outer.size.height/2);
    if (screen) {
        NSRect work=screen.visibleFrame;
        outer.origin.x=MAX(NSMinX(work),MIN(outer.origin.x,NSMaxX(work)-outer.size.width));
        outer.origin.y=MAX(NSMinY(work),MIN(outer.origin.y,NSMaxY(work)-outer.size.height));
    }
    NSRect frame=[NSWindow contentRectForFrameRect:outer styleMask:style];
    AsbFileExplorer *explorer=[AsbFileExplorer new];explorer.owner=viewer;explorer.identity=identity;explorer.page=page;
    explorer.window=[[AsbFileExplorerWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
    explorer.window.minSize=NSMakeSize(MIN(580,outer.size.width),MIN(380,outer.size.height));explorer.window.title=[NSString stringWithFormat:@"File Transfer - %@",@(vm->name)];explorer.window.releasedWhenClosed=NO;explorer.window.delegate=explorer;
    explorer.window.collectionBehavior=NSWindowCollectionBehaviorMoveToActiveSpace|NSWindowCollectionBehaviorFullScreenAuxiliary;
    WKWebViewConfiguration *config=[WKWebViewConfiguration new];
    [config.userContentController addScriptMessageHandler:explorer name:@"host"];
    explorer.web=[[WKWebView alloc] initWithFrame:NSMakeRect(0,0,frame.size.width,frame.size.height) configuration:config];
    explorer.web.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;explorer.web.navigationDelegate=explorer;
    explorer.window.contentView=explorer.web;
    __weak AsbFileExplorer *weakExplorer=explorer;
    explorer.ownerCloseObserver=[NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillCloseNotification object:viewer queue:nil usingBlock:^(NSNotification *note) { (void)note;[weakExplorer close]; }];
    [explorer.window makeKeyAndOrderFront:nil];
    [explorer.web loadFileURL:page allowingReadAccessToURL:directory];
}
