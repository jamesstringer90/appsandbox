#pragma once
#include <stdint.h>
#include <stddef.h>
#include "protocol.h"
#include "../../tools/transport/asb_automation.h"

#define ASB_BATCH_DESKTOP 1u
#define ASB_BATCH_GAMEPAD(slot) (2u<<(slot))

static inline uint32_t asb_mouse_coordinate(double fraction, uint32_t pixels, int normalized)
{
    if (!pixels || !(fraction > 0)) return 0;
    if (fraction >= 1) return normalized ? INPUT_MOUSE_ABSOLUTE_MAX : pixels - 1;
    if (normalized) return (uint32_t)(fraction * INPUT_MOUSE_ABSOLUTE_MAX + 0.5);
    return (uint32_t)(fraction * pixels);
}

static inline InputPacket asb_mouse_move(double x, double y, uint32_t width, uint32_t height, int version)
{
    int normalized = version >= INPUT_MOUSE_NORMALIZED_VERSION;
    InputPacket packet = { INPUT_MAGIC, INPUT_MOUSE_MOVE,
        asb_mouse_coordinate(x, width, normalized), asb_mouse_coordinate(y, height, normalized),
        normalized ? INPUT_MOUSE_NORMALIZED : 0 };
    return packet;
}

typedef struct {
    uint32_t version,attached,active,error[INPUT_PAD_SLOTS];
    uint32_t motors[INPUT_PAD_SLOTS][2],motor_sequence[INPUT_PAD_SLOTS];
} AsbGamepadStatus;

static inline uint32_t asb_gamepad_error(const AsbGamepadStatus *pads)
{
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) if (pads->error[i]) return pads->error[i];
    return 0;
}

typedef int (*AsbInputEmit)(void *context,const InputPacket *packet);
typedef struct {
    uint32_t generation,work_id,cancelled_work,owner,working,paused,cancelled;
    uint32_t cursor_x,cursor_y,buttons,transition,transition_id,sequence;
    AsbGamepadStatus gamepads;
    uint32_t keyboard_version,unicode_id,unicode_error;
    uint32_t batches,barriers[1+INPUT_PAD_SLOTS];
    uint8_t scan[2][256],vk[2][256],legacy[256];
    AsbInputEmit emit;
    void *context;
} AsbInputRouter;
void asb_input_router_init(AsbInputRouter *router,AsbInputEmit emit,void *context);
uint32_t asb_input_router_request(AsbInputRouter *router,uint32_t work);
uint32_t asb_input_router_control(AsbInputRouter *router,uint32_t command,uint32_t work);
uint32_t asb_input_router_send(AsbInputRouter *router,int agent,uint32_t generation,const InputPacket *packet);
void asb_input_router_observe(AsbInputRouter *router,int agent,const InputPacket *packet);
uint32_t asb_input_router_begin_batch(AsbInputRouter *,uint32_t lease,uint32_t devices);
uint32_t asb_input_router_barrier(AsbInputRouter *,uint32_t lease,uint32_t devices,uint32_t **pending);
uint32_t asb_input_router_result(AsbInputRouter *,uint32_t lease,uint32_t devices,uint32_t *pending);
int asb_input_router_reply(AsbInputRouter *router,const InputPacket *packet);
void asb_input_router_disconnect(AsbInputRouter *router);
uint32_t asb_input_router_flags(const AsbInputRouter *router);
