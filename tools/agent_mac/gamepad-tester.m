#import <Cocoa/Cocoa.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDKeys.h>
#include "../../src/core/protocol.h"

typedef NSView *Canvas;
static NSFont *normal,*bold,*large,*mono;
#define RGB(r,g,b) (((r)<<16)|((g)<<8)|(b))

static NSColor *color(unsigned rgb)
{
    return [NSColor colorWithSRGBRed:(rgb>>16)/255.0 green:((rgb>>8)&255)/255.0 blue:(rgb&255)/255.0 alpha:1];
}

static void box(Canvas view,int x,int y,int width,int height,int radius,unsigned rgb)
{
    [color(rgb) setFill];
    [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x,y,width,height) xRadius:radius/2.0 yRadius:radius/2.0] fill];
}

static void label(Canvas view,int x,int y,NSFont *font,unsigned rgb,const wchar_t *text)
{
    NSString *string=[[NSString alloc] initWithBytes:text length:wcslen(text)*sizeof(*text) encoding:NSUTF32LittleEndianStringEncoding];
    NSDictionary *style=@{NSFontAttributeName:font,NSForegroundColorAttributeName:color(rgb)};
    NSSize size=[string sizeWithAttributes:style];
    [string drawAtPoint:NSMakePoint(x-size.width/2,y-size.height/2) withAttributes:style];
}

#include "../gamepad/gamepad-panel.h"

@interface GamepadPanel:NSView
@property(nonatomic) unsigned slot;
@property(nonatomic) IOHIDDeviceRef device;
- (void)report:(const uint8_t *)bytes;
@end

@implementation GamepadPanel {
    PanelState _state;
    unsigned _guide,_share,_pulse;
}

- (BOOL)isFlipped { return YES; }

- (void)setDevice:(IOHIDDeviceRef)device {
    _device=device;
    _state=(PanelState){.source=L"HID",.online=device!=NULL,.limit=1023};
    _guide=_share=0;
    ++_pulse;
    self.needsDisplay=YES;
}

- (void)report:(const uint8_t *)bytes {
    unsigned keys=bytes[0]|(bytes[1]<<8);
    unsigned hat=bytes[2]&15;
    int16_t axes[6];
    memcpy(axes,bytes+3,sizeof(axes));
    _state.lx=axes[0];_state.ly=-axes[1];_state.rx=axes[2];_state.ry=-axes[3];
    _state.lt=axes[4];_state.rt=axes[5];
    static const unsigned order[]={4,5,0,0,0,0,0,1,2,3,8,9,6,7};
    for (unsigned i=0;i<PANEL_COUNT(order);++i) _state.down[i]=(keys>>order[i])&1;
    _state.down[2]=hat==7 || hat<=1;
    _state.down[3]=hat>=3 && hat<=5;
    _state.down[4]=hat>=5 && hat<=7;
    _state.down[5]=hat>=1 && hat<=3;
    _guide=(keys>>10)&1;_share=(keys>>11)&1;
    ++_state.packet;
    self.needsDisplay=YES;
}

- (void)drawRect:(NSRect)dirty {
    wchar_t status[64];
    swprintf(status,PANEL_COUNT(status),L"Guide %ls     /     Share %ls",_guide?L"DOWN":L"up",_share?L"DOWN":L"up");
    draw_panel(self,self.slot,&_state,status);
    for (int i=0;i<3;++i) {
        box(self,370+130*i,395,120,36,12,_device?LINE:PANEL);
        label(self,430+130*i,413,bold,_device?INK:DIM,motor_names[i]);
    }
}

- (void)mouseDown:(NSEvent *)event {
    NSPoint point=[self convertPoint:event.locationInWindow fromView:nil];
    if (!_device) return;
    for (int i=0;i<3;++i) {
        if (!NSPointInRect(point,NSMakeRect(370+130*i,395,120,36))) continue;
        uint8_t motors[]={3,0,0,i==1?0:65,i==0?0:65,70,0,0};
        _state.error=IOHIDDeviceSetReport(_device,kIOHIDReportTypeOutput,0,motors,sizeof(motors));
        _state.vibrating=!_state.error;
        self.needsDisplay=YES;
        unsigned pulse=++_pulse;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,700*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            if (pulse==self->_pulse) { self->_state.vibrating=0;self.needsDisplay=YES; }
        });
    }
}
@end

static NSWindow *windows[INPUT_PAD_SLOTS];
static GamepadPanel *panels[INPUT_PAD_SLOTS];

static void show_panel(unsigned slot,IOHIDDeviceRef device)
{
    if (!windows[slot]) {
        NSRect frame=NSMakeRect(0,0,WIDTH,HEIGHT);
        NSWindow *window=[[NSWindow alloc] initWithContentRect:frame
            styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable
            backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed=NO;
        window.title=[NSString stringWithFormat:@"App Sandbox Virtual Gamepad %u",slot+1];
        panels[slot]=[[GamepadPanel alloc] initWithFrame:frame];
        panels[slot].slot=slot;
        window.contentView=panels[slot];
        [window center];
        [window setFrameOrigin:NSMakePoint(window.frame.origin.x+32*slot,window.frame.origin.y-32*slot)];
        windows[slot]=window;
    }
    panels[slot].device=device;
    if (device) {
        uint8_t report[15];CFIndex length=sizeof(report);
        if (!IOHIDDeviceGetReport(device,kIOHIDReportTypeInput,0,report,&length) && length==sizeof(report))
            [panels[slot] report:report];
    }
    [windows[slot] makeKeyAndOrderFront:nil];
}

static void connected(void *context,IOReturn result,void *sender,IOHIDDeviceRef device)
{
    NSString *serial=(__bridge NSString *)IOHIDDeviceGetProperty(device,CFSTR(kIOHIDSerialNumberKey));
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i)
        if ([serial isEqualToString:[NSString stringWithFormat:@"AppSandbox-Gamepad-%u",i]]) show_panel(i,device);
}

static void disconnected(void *context,IOReturn result,void *sender,IOHIDDeviceRef device)
{
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) if (panels[i].device==device) panels[i].device=NULL;
}

static void received(void *context,IOReturn result,void *sender,IOHIDReportType type,uint32_t reportID,
                     uint8_t *report,CFIndex length)
{
    if (result || type!=kIOHIDReportTypeInput || length!=15) return;
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) if (panels[i].device==sender) [panels[i] report:report];
}

@interface Tester:NSObject<NSApplicationDelegate>
@end
@implementation Tester
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { return YES; }
@end

int main(void)
{
    @autoreleasepool {
        NSApplication *app=NSApplication.sharedApplication;
        __attribute__((objc_precise_lifetime)) Tester *delegate=[Tester new];
        app.delegate=delegate;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        normal=[NSFont systemFontOfSize:14];
        bold=[NSFont boldSystemFontOfSize:14];
        large=[NSFont boldSystemFontOfSize:22];
        mono=[NSFont monospacedSystemFontOfSize:13 weight:NSFontWeightRegular];
        IOHIDManagerRef manager=IOHIDManagerCreate(kCFAllocatorDefault,kIOHIDOptionsTypeNone);
        if (!manager) return 1;
        NSDictionary *match=@{@kIOHIDProductKey:@"App Sandbox Virtual Gamepad"};
        IOHIDManagerSetDeviceMatching(manager,(__bridge CFDictionaryRef)match);
        IOHIDManagerRegisterDeviceMatchingCallback(manager,connected,NULL);
        IOHIDManagerRegisterDeviceRemovalCallback(manager,disconnected,NULL);
        IOHIDManagerRegisterInputReportCallback(manager,received,NULL);
        IOHIDManagerScheduleWithRunLoop(manager,CFRunLoopGetMain(),kCFRunLoopCommonModes);
        show_panel(0,NULL);
        if (IOHIDManagerOpen(manager,kIOHIDOptionsTypeNone)!=kIOReturnSuccess) { CFRelease(manager);return 1; }
        [app activateIgnoringOtherApps:YES];
        [app run];
        IOHIDManagerClose(manager,kIOHIDOptionsTypeNone);
        CFRelease(manager);
    }
    return 0;
}
