#import "vm_gamepad.h"
#import <GameController/GameController.h>
#import <CoreHaptics/CoreHaptics.h>
#include "headless_vm.h"
#include "../core/gamepad.h"

static int send_pad(void *input,const InputPacket *packet)
{
    return !asb_mac_input_send(input,0,0,packet);
}

@interface AsbController:NSObject
@property(nonatomic,strong) GCController *controller;
- (void)detach:(AsbMacInput *)input;
- (void)sample:(AsbMacInput *)input status:(const AsbGamepadStatus *)status used:(unsigned *)used;
@end

@implementation AsbController {
    AsbGamepad _pad;
    CHHapticEngine *_engines[4];
    id<CHHapticPatternPlayer> _players[4];
    float _strength[4];
    NSMutableDictionary<NSString *,NSNumber *> *_gestures;
}

- (instancetype)init {
    if ((self=[super init])) _pad.slot=INPUT_PAD_SLOTS;
    return self;
}

- (void)motor:(unsigned)i locality:(GCHapticsLocality)where strength:(float)strength {
    if (!strength && !_engines[i]) return;
    if (!_engines[i]) {
        CHHapticEngine *engine=[self.controller.haptics createEngineWithLocality:where];
        if (!engine) return;
        _engines[i]=engine;
        __weak AsbController *owner=self;
        __weak CHHapticEngine *source=engine;
        void (^reset)(void)=^{
            dispatch_async(dispatch_get_main_queue(),^{
                AsbController *pad=owner;
                if (!pad || pad->_engines[i]!=source) return;
                pad->_players[i]=nil;pad->_engines[i]=nil;pad->_strength[i]=0;
            });
        };
        engine.resetHandler=reset;
        engine.stoppedHandler=^(CHHapticEngineStoppedReason reason){ reset(); };
        [engine startWithCompletionHandler:^(NSError *error){
            dispatch_async(dispatch_get_main_queue(),^{
                AsbController *pad=owner;
                CHHapticEngine *current=source;
                if (!pad || !current || pad->_engines[i]!=current) return;
                if (error) { pad->_engines[i]=nil;return; }
                CHHapticEvent *event=[[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                    parameters:@[] relativeTime:0 duration:GCHapticDurationInfinite];
                CHHapticPattern *pattern=[[CHHapticPattern alloc] initWithEvents:@[event] parameters:@[] error:nil];
                if (pattern) pad->_players[i]=[current createPlayerWithPattern:pattern error:nil];
                if (!pad->_players[i]) pad->_engines[i]=nil;
            });
        }];
        return;
    }
    id<CHHapticPatternPlayer> player=_players[i];
    if (!player || _strength[i]==strength) return;
    if (!strength) [player stopAtTime:CHHapticTimeImmediate error:nil];
    else {
        if (!_strength[i] && ![player startAtTime:CHHapticTimeImmediate error:nil]) return;
        CHHapticDynamicParameter *intensity=[[CHHapticDynamicParameter alloc]
            initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl value:strength relativeTime:0];
        [player sendParameters:@[intensity] atTime:CHHapticTimeImmediate error:nil];
    }
    _strength[i]=strength;
}

- (void)detach:(AsbMacInput *)input {
    asb_gamepad_detach(&_pad,input?send_pad:NULL,input);
    for (NSString *key in _gestures)
        self.controller.physicalInputProfile.buttons[key].preferredSystemGestureState=_gestures[key].integerValue;
    _gestures=nil;
    for (unsigned i=0;i<4;++i) {
        [_players[i] stopAtTime:CHHapticTimeImmediate error:nil];
        [_engines[i] stopWithCompletionHandler:nil];
        _players[i]=nil;_engines[i]=nil;_strength[i]=0;
    }
}

- (void)sample:(AsbMacInput *)input status:(const AsbGamepadStatus *)status used:(unsigned *)used {
    GCExtendedGamepad *g=self.controller.extendedGamepad;
    if (!g) { [self detach:input];return; }
    GCControllerButtonInput *share=self.controller.physicalInputProfile.buttons[GCInputButtonShare];
    if ([g isKindOfClass:GCDualSenseGamepad.class]) share=((GCDualSenseGamepad *)g).touchpadButton;
    else if ([g isKindOfClass:GCDualShockGamepad.class]) share=((GCDualShockGamepad *)g).touchpadButton;
    GCControllerButtonInput *buttons[]={g.buttonMenu,g.buttonOptions,g.buttonA,g.buttonB,g.buttonX,g.buttonY,
        g.dpad.up,g.dpad.down,g.dpad.left,g.dpad.right,g.leftShoulder,g.rightShoulder,
        g.leftThumbstickButton,g.rightThumbstickButton,g.buttonHome,share};
    unsigned mask=0;
    for (unsigned i=0;i<16;++i) if (buttons[i].isPressed) mask|=1u<<i;
    if (!asb_gamepad_update(&_pad,status,used,mask,g.leftTrigger.value,g.rightTrigger.value,
        g.leftThumbstick.xAxis.value,g.leftThumbstick.yAxis.value,g.rightThumbstick.xAxis.value,
        g.rightThumbstick.yAxis.value,send_pad,input)) return;
    if (!_gestures) {
        _gestures=[NSMutableDictionary dictionary];
        NSDictionary *profile=self.controller.physicalInputProfile.buttons;
        for (NSString *key in profile) {
            GCControllerButtonInput *button=profile[key];
            if (!button.isBoundToSystemGesture) continue;
            _gestures[key]=@(button.preferredSystemGestureState);
            button.preferredSystemGestureState=GCSystemGestureStateDisabled;
        }
    }
    GCDeviceHaptics *haptics=self.controller.haptics;
    if (!haptics) return;
    AsbRumble r=asb_gamepad_rumble(&_pad,status,asb_mac_milliseconds());
    NSSet *localities=haptics.supportedLocalities;
    if ([localities containsObject:GCHapticsLocalityLeftHandle] && [localities containsObject:GCHapticsLocalityRightHandle]) {
        [self motor:0 locality:GCHapticsLocalityLeftHandle strength:r.low];
        [self motor:1 locality:GCHapticsLocalityRightHandle strength:r.high];
    } else [self motor:0 locality:GCHapticsLocalityDefault strength:MAX(r.low,r.high)];
    if ([localities containsObject:GCHapticsLocalityLeftTrigger]) [self motor:2 locality:GCHapticsLocalityLeftTrigger strength:r.left];
    if ([localities containsObject:GCHapticsLocalityRightTrigger]) [self motor:3 locality:GCHapticsLocalityRightTrigger strength:r.right];
}
@end

@implementation AsbGamepads {
    AsbMacInput *_input;
    NSMutableArray<AsbController *> *_controllers;
    NSTimer *_timer;
    uint32_t _generation;
    uint64_t _identity;
}

- (instancetype)initWithVmId:(uint64_t)identity {
    if (!(self=[super init])) return nil;
    _identity=identity;
    _controllers=[NSMutableArray array];
    NSNotificationCenter *center=NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(refresh:) name:GCControllerDidConnectNotification object:nil];
    [center addObserver:self selector:@selector(refresh:) name:GCControllerDidDisconnectNotification object:nil];
    [self refresh:nil];
    return self;
}

- (void)refresh:(NSNotification *)notification {
    NSArray<GCController *> *devices=GCController.controllers;
    for (AsbController *pad in _controllers.copy) {
        if ([devices containsObject:pad.controller]) continue;
        [pad detach:_input];[_controllers removeObject:pad];
    }
    for (GCController *device in devices) {
        if (!device.extendedGamepad) continue;
        BOOL found=NO;
        for (AsbController *pad in _controllers) if (pad.controller==device) { found=YES;break; }
        if (found) continue;
        AsbController *pad=[AsbController new];pad.controller=device;
        [_controllers addObject:pad];
    }
    if (!_controllers.count) {
        [_timer invalidate];_timer=nil;
        asb_mac_input_gamepads(_input,0);
        asb_mac_input_release(_input);_input=NULL;_generation=0;
    } else if (!_timer) {
        __weak AsbGamepads *owner=self;
        _timer=[NSTimer timerWithTimeInterval:1.0/120 repeats:YES block:^(NSTimer *timer){ [owner poll]; }];
        [NSRunLoop.mainRunLoop addTimer:_timer forMode:NSRunLoopCommonModes];
        [self poll];
    }
}

- (void)poll {
    if (!_input) {
        AsbMacHeadlessTarget target;
        if (!asb_mac_target(_identity,&target)) return;
        _input=asb_mac_input_session(&target);asb_mac_channel_release(target.channel);
        if (!_input) return;
        asb_mac_input_gamepads(_input,1);
    }
    AsbMacInputStatus status;
    asb_mac_input_status(_input,&status);
    BOOL active=status.gamepads.version && (status.flags&ASB_STATUS_USER_HAS_CONTROL);
    if (status.generation!=_generation || !active) {
        if (_generation) for (AsbController *pad in _controllers) [pad detach:NULL];
        _generation=active?status.generation:0;
    }
    if (!active) return;
    unsigned used=status.gamepads.attached;
    for (AsbController *pad in _controllers) [pad sample:_input status:&status.gamepads used:&used];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [_timer invalidate];
    for (AsbController *pad in _controllers) [pad detach:_input];
    asb_mac_input_gamepads(_input,0);asb_mac_input_release(_input);
}
@end
