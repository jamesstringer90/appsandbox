#import "file_explorer.h"
#import <WebKit/WebKit.h>
#import "asb_core_mac.h"

static const char *string_field(NSDictionary *body,NSString *key)
{
    id value=body[key];return [value isKindOfClass:NSString.class]?[value UTF8String]:NULL;
}

uint32_t asb_mac_file_execute(const AsbFilesTarget *target,NSString *operation,NSDictionary *body,uint64_t identity,id *result)
{
    if (![operation isKindOfClass:NSString.class] || ![body isKindOfClass:NSDictionary.class]) return ASB_FILES_INVALID;
    id offset=body[@"offset"],limit=body[@"limit"],hidden=body[@"hideHidden"],cleared=body[@"hideCleared"];
    if ((offset && (![offset isKindOfClass:NSNumber.class] || [offset longLongValue]<0 || [offset longLongValue]>10000000)) ||
        (limit && (![limit isKindOfClass:NSNumber.class] || [limit longLongValue]<1 || [limit longLongValue]>512)) ||
        (hidden && ![hidden isKindOfClass:NSNumber.class]) || (cleared && ![cleared isKindOfClass:NSNumber.class])) return ASB_FILES_INVALID;
    AsbFileItem *items=NULL;unsigned count=0;
    if ([operation isEqualToString:@"file_transfer_batch"]) {
        id entries=body[@"items"];
        if (![entries isKindOfClass:NSArray.class] || ![entries count] || [entries count]>ASB_FILE_BATCH_MAX) return ASB_FILES_INVALID;
        count=(unsigned)[entries count];items=calloc(count,sizeof(*items));if (!items) return ASB_FILES_MEMORY;
        for (unsigned i=0;i<count;++i) {
            id entry=entries[i];if (![entry isKindOfClass:NSDictionary.class]) { free(items);return ASB_FILES_INVALID; }
            items[i]=(AsbFileItem){string_field(entry,@"name"),string_field(entry,@"mode")};
            if (!items[i].name || !items[i].mode) { free(items);return ASB_FILES_INVALID; }
        }
    }
    AsbFileRequest request={operation.UTF8String,string_field(body,@"side"),string_field(body,@"path"),
        string_field(body,@"direction"),string_field(body,@"mode"),string_field(body,@"hostPath"),string_field(body,@"guestPath"),
        identity?identity:asb_file_id_parse(string_field(body,@"transferId")),[offset unsignedIntValue],[limit unsignedIntValue],[hidden boolValue],items,count,
        string_field(body,@"search"),string_field(body,@"exactName"),string_field(body,@"sort"),string_field(body,@"minSize"),string_field(body,@"maxSize"),
        string_field(body,@"minModified"),string_field(body,@"maxModified"),[cleared boolValue]};
    char *json=NULL;uint32_t error=asb_file_execute(target,&request,&json);free(items);
    if (!error) {
        NSData *data=[NSData dataWithBytes:json length:strlen(json)];
        *result=[NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if (!*result) error=ASB_FILES_DATA;
    }
    asb_file_free(json);return error;
}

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
- (void)post:(NSDictionary *)message {
    if (self.closed) return;
    NSData *data=[NSJSONSerialization dataWithJSONObject:message options:0 error:nil];
    if (!data) return;
    NSString *json=[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    [self.web evaluateJavaScript:[NSString stringWithFormat:@"window.onHostMessage && window.onHostMessage(%@)",json] completionHandler:nil];
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)controller;
    if (self.closed || !message.frameInfo.isMainFrame || ![message.frameInfo.request.URL isEqual:self.page] || ![message.body isKindOfClass:NSString.class]) return;
    NSDictionary *body=[NSJSONSerialization JSONObjectWithData:[(NSString *)message.body dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    if (![body isKindOfClass:NSDictionary.class]) return;
    NSString *operation=body[@"action"];
    if (![operation isKindOfClass:NSString.class]) return;
    if ([operation isEqualToString:@"close"]) { [self close];return; }
    if ([operation isEqualToString:@"uiReady"]) { [self post:@{@"type":@"ready"}];return; }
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
            id response=nil;uint32_t error=asb_mac_file_execute(&target,operation,body,0,&response);
            asb_mac_channel_release(target.channel);
            dispatch_async(dispatch_get_main_queue(),^{
                [weakSelf post:@{@"type":@"result",@"requestId":requestId,@"error":@(asb_file_error(error)),@"result":response ?: @{} }];
            });
        }
    }];
}
- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))handler {
    (void)webView;handler([action.request.URL isEqual:self.page]?WKNavigationActionPolicyAllow:WKNavigationActionPolicyCancel);
}
- (BOOL)windowShouldClose:(NSWindow *)sender { (void)sender;[self close];return NO; }
- (void)close {
    if (self.closed) return;self.closed=YES;
    if (self.ownerCloseObserver) [NSNotificationCenter.defaultCenter removeObserver:self.ownerCloseObserver];
    self.ownerCloseObserver=nil;
    [self.web.configuration.userContentController removeScriptMessageHandlerForName:@"host"];
    self.window.delegate=nil;self.web.navigationDelegate=nil;
    if (self.owner.attachedSheet==self.window) [self.owner endSheet:self.window];
    [self.window orderOut:nil];
}
@end

void asb_mac_open_file_explorer(NSWindow *viewer,uint64_t identity)
{
    if (!viewer || viewer.attachedSheet || !identity) return;
    NSURL *directory=[NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"web" isDirectory:YES];
    NSURL *page=[directory URLByAppendingPathComponent:@"file-explorer.html"];
    NSWindowStyleMask style=NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskResizable;
    NSRect outer=NSMakeRect(0,0,viewer.frame.size.width*.9,viewer.frame.size.height*.9);
    NSScreen *screen=viewer.screen ?: NSScreen.mainScreen;
    if (screen) {
        NSRect work=screen.visibleFrame;
        outer.size.width=MIN(outer.size.width,work.size.width);
        outer.size.height=MIN(outer.size.height,work.size.height);
    }
    NSRect frame=[NSWindow contentRectForFrameRect:outer styleMask:style];frame.origin=NSZeroPoint;
    AsbFileExplorer *explorer=[AsbFileExplorer new];explorer.owner=viewer;explorer.identity=identity;explorer.page=page;
    explorer.window=[[NSWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
    explorer.window.minSize=NSMakeSize(MIN(580,outer.size.width),MIN(380,outer.size.height));explorer.window.title=@"File transfer";explorer.window.releasedWhenClosed=NO;explorer.window.delegate=explorer;
    WKWebViewConfiguration *config=[WKWebViewConfiguration new];
    [config.userContentController addScriptMessageHandler:explorer name:@"host"];
    explorer.web=[[WKWebView alloc] initWithFrame:frame configuration:config];
    explorer.web.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;explorer.web.navigationDelegate=explorer;
    explorer.window.contentView=explorer.web;
    __weak AsbFileExplorer *weakExplorer=explorer;
    explorer.ownerCloseObserver=[NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillCloseNotification object:viewer queue:nil usingBlock:^(NSNotification *note) { (void)note;[weakExplorer close]; }];
    [viewer beginSheet:explorer.window completionHandler:^(NSModalResponse response) { (void)response;[explorer close]; }];
    [explorer.web loadFileURL:page allowingReadAccessToURL:directory];
}
