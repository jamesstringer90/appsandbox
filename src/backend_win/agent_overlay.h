#pragma once
#include "headless_vm.h"

typedef struct AgentOverlay AgentOverlay;

AgentOverlay *agent_overlay_create(HWND render, HWND notify, UINT take_control_message, UINT options_message, UINT64 vm_id);
void agent_overlay_viewer_options(AgentOverlay *overlay, UINT enabled, UINT checked, BOOL windowsGuest);
void agent_overlay_submenu(AgentOverlay *overlay, UINT option, HMENU menu);
BOOL agent_overlay_submenu_open(AgentOverlay *overlay, UINT option);
BOOL agent_overlay_open_files(AgentOverlay *,const AsbHeadlessTarget *);
void agent_overlay_set_layout(AgentOverlay *overlay, BOOL fullscreen, int bar_height, int bar_inset, int caption_width);
BOOL agent_overlay_is_ready(AgentOverlay *overlay);
BOOL agent_overlay_light(AgentOverlay *overlay);
/* Called on the viewer thread after WebView has reported its layout. */
BOOL agent_overlay_detach_fullscreen(AgentOverlay *overlay, BOOL supported);
void agent_overlay_destroy(AgentOverlay *overlay);
void agent_overlay_update(AgentOverlay *overlay, int state, int x, int y,
                          UINT frame_width, UINT frame_height, BOOL waiting, BOOL finished);
void agent_overlay_resize(AgentOverlay *overlay);
BOOL agent_overlay_hit_test(AgentOverlay *overlay, POINT point);
void agent_overlay_pointer_activity(AgentOverlay *overlay);
BOOL agent_overlay_mouse(AgentOverlay *overlay, UINT message, WPARAM keys, LPARAM position);
void agent_overlay_cancel_input(AgentOverlay *overlay);
UINT32 agent_overlay_work_id(AgentOverlay *overlay);

