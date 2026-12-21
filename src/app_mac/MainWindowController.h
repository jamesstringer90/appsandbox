#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

@interface MainWindowController : NSWindowController <NSWindowDelegate, WKNavigationDelegate, WKScriptMessageHandler>
@property (nonatomic, strong) WKWebView *webView;
@property (nonatomic, readonly) NSDictionary *viewerGrid;
- (void)setDialogHeight:(CGFloat)height;
- (void)setRowsHeight:(CGFloat)height maximum:(CGFloat)maximum;
- (void)setViewerGrid:(NSDictionary *)message;
- (void)focusGridViewer:(uint64_t)vmId;
- (NSArray<NSDictionary *> *)hostMonitors;
- (NSScreen *)screenForMonitorId:(NSString *)monitorId;
- (void)toggleGridFullscreen;
- (BOOL)showGridOnScreen:(NSScreen *)screen expandedVmId:(NSString *)vmId;
@end
