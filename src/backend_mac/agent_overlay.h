#import <Cocoa/Cocoa.h>
#include "../core/viewer_options.h"

FOUNDATION_EXPORT NSString *const AsbAgentOverlayLayerName;
@interface AsbViewerWindow:NSWindow <NSMenuDelegate, NSToolbarDelegate>
@property(nonatomic,copy) NSString *vmName;
@property(nonatomic) uint64_t vmId;
@property(nonatomic,readonly) uint32_t sharingState;
@property(nonatomic) uint32_t lastGridOptions;
@property(nonatomic,readonly) BOOL viewerFullscreen;
@property(nonatomic,readonly) BOOL inGrid;
@property(nonatomic,copy) void (^gridWillResize)(NSSize size);
@property(nonatomic,copy) void (^gridDidShow)(void);
- (void)placeInGrid:(NSWindow *)host frame:(NSRect)frame;
- (void)setGridPanelRect:(NSRect)rect dragVmId:(uint64_t)dragVmId;
@property(nonatomic,copy) uint32_t (^displayOptions)(NSMenu *menu);
- (void)installToolbarWithPowerMenu:(NSMenu *)menu;
- (BOOL)setFullscreenEnabled:(BOOL)enabled;
- (void)fullscreenTransitionFinished;
- (void)startAudio;
- (void)populateViewerMenu:(NSMenu *)menu;
@end

@interface AsbVmMenuPanel : NSPanel
+ (void)showInWindow:(NSWindow *)host atPoint:(NSPoint)point alignRight:(BOOL)alignRight
              viewer:(AsbViewerWindow *)viewer toolbar:(NSUInteger)toolbar shortcut:(NSInteger)shortcut
             actions:(NSArray<NSDictionary *> *)actions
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
