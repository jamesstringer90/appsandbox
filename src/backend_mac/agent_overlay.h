#import <Cocoa/Cocoa.h>
#include <stdint.h>

FOUNDATION_EXPORT NSString *const AsbAgentOverlayLayerName;
@interface AsbViewerWindow:NSWindow
@property(nonatomic,copy) NSString *vmName;
@property(nonatomic) uint64_t vmId;
@property(nonatomic,readonly) BOOL viewerFullscreen;
@property(nonatomic,readonly) BOOL inGrid;
@property(nonatomic,copy) void (^gridWillResize)(NSSize size);
@property(nonatomic,copy) void (^gridDidShow)(void);
- (void)placeInGrid:(NSWindow *)host frame:(NSRect)frame;
- (void)setGridPanelRect:(NSRect)rect dragVmId:(uint64_t)dragVmId;
@property(nonatomic,copy) void (^populateViewerOptions)(NSMenu *menu);
- (BOOL)setFullscreenEnabled:(BOOL)enabled;
- (void)fullscreenTransitionFinished;
- (void)populateViewerMenu:(NSMenu *)menu;
@end

@interface AsbVmMenuPanel : NSPanel
+ (void)showInWindow:(NSWindow *)host atPoint:(NSPoint)point alignRight:(BOOL)alignRight
              viewer:(AsbViewerWindow *)viewer actions:(NSArray<NSDictionary *> *)actions
              select:(void (^)(NSString *action))select;
@end

@interface AsbAgentOverlay:NSObject
@property(nonatomic,readonly) BOOL blocksInput;
@property(nonatomic,copy) void (^prepareForAgentInput)(void);
- (instancetype)initWithView:(NSView *)view vmId:(uint64_t)identity;
- (BOOL)handleViewerMouseEvent:(NSEvent *)event;
- (void)cancelInput;
- (void)invalidate;
@end
