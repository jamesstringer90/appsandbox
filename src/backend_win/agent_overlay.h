#pragma once
#include "headless_vm.h"

typedef struct AgentOverlay AgentOverlay;

AgentOverlay *agent_overlay_create(HWND render, HWND notify, UINT take_control_message, UINT fullscreen_message, UINT options_message, UINT64 vm_id);
void agent_overlay_viewer_options(AgentOverlay *overlay, UINT enabled, UINT checked, BOOL windowsGuest);
void agent_overlay_submenu(AgentOverlay *overlay, HMENU menu);
BOOL agent_overlay_submenu_open(AgentOverlay *overlay);
BOOL agent_overlay_open_files(AgentOverlay *,const AsbHeadlessTarget *);
void agent_overlay_set_fullscreen(AgentOverlay *overlay, BOOL enabled);
BOOL agent_overlay_is_ready(AgentOverlay *overlay);
void agent_overlay_destroy(AgentOverlay *overlay);
void agent_overlay_update(AgentOverlay *overlay, int state, int x, int y,
                          UINT frame_width, UINT frame_height, BOOL waiting, BOOL finished);
void agent_overlay_resize(AgentOverlay *overlay);
BOOL agent_overlay_hit_test(AgentOverlay *overlay, POINT point);
void agent_overlay_pointer_activity(AgentOverlay *overlay);
BOOL agent_overlay_mouse(AgentOverlay *overlay, UINT message, WPARAM keys, LPARAM position);
void agent_overlay_cancel_input(AgentOverlay *overlay);
UINT32 agent_overlay_work_id(AgentOverlay *overlay);

