#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <math.h>
#include <shlwapi.h>
#include <dwmapi.h>
#include "WebView2.h"
#include "agent_overlay.h"
#include "viewer_options.h"
#include "file_explorer.h"
#include "headless_vm.h"
#include "dcomp_c.h"
#include "webview2_bridge.h"
#include "ui.h"
#include "../../tools/transport/asb_automation.h"

#pragma comment(lib,"dcomp.lib")

struct AgentOverlay {
    AsbVmId vm_id;
    LONG refs;
    HWND render,notify;
    UINT take_message,options_message;
    BOOL fullscreen,light;
    BOOL fullscreen_layout_ready, detached, detach_failed;
    ULONGLONG reattach_at;
    int fullscreen_zone,bar_height,submenu_option;
    UINT enabled,checked;
    wchar_t url[MAX_PATH*3];
    BOOL closed,ready,hovered,waiting,finished;
    int state,x,y;
    UINT frame_width,frame_height;
    double dpi;
    RECT bounds,menu_bounds,toolbar_bounds,options_bounds,submenu_bounds;
    wchar_t context_json[4096];
    ULONGLONG context_check;
    ULONGLONG pointer_next;
    POINT pointer;
    BOOL pointer_known;
    UINT32 work_id;
    UINT mouse_buttons;
    EventRegistrationToken message_token;
    BOOL has_message_token;
    AsbDCompDevice *device;
    AsbDCompTarget *target;
    IUnknown *visual;
    ICoreWebView2CompositionController *composition;
    ICoreWebView2Controller *controller;
    ICoreWebView2 *webview;
    ICoreWebView2Environment *environment;
};

static HMODULE g_loader;
static SRWLOCK g_loader_lock = SRWLOCK_INIT;

static BOOL active(const AgentOverlay *s)
{
    return !s->closed && s->ready && !s->finished && s->state==ASB_CONTROL_AGENT;
}

static BOOL menu_visible(const AgentOverlay *s)
{
    return !s->closed && s->ready && !s->finished && (active(s) || s->waiting);
}

static void overlay_error(AgentOverlay *s,const wchar_t *step,HRESULT hr)
{
    (void)s;
    ui_log(L"Agent overlay: %s failed (0x%08X)",step,(unsigned)hr);
}

static void state_addref(void *state)
{
    AgentOverlay *s=state;
    InterlockedIncrement(&s->refs);
}

static void state_release(void *state)
{
    AgentOverlay *s=state;
    if (!InterlockedDecrement(&s->refs)) free(s);
}

WEBVIEW2_CALLBACK_METHODS(env,ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
WEBVIEW2_CALLBACK_METHODS(ctrl,ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler)
WEBVIEW2_CALLBACK_METHODS(message,ICoreWebView2WebMessageReceivedEventHandler)

static void leave(AgentOverlay *s)
{
    if (s->hovered && s->webview) {
        s->webview->lpVtbl->PostWebMessageAsJson(s->webview,L"{\"type\":\"input\",\"kind\":\"leave\"}");
    }
    s->hovered=FALSE;
}

static void update(AgentOverlay *s)
{
    wchar_t json[4608];
    double px=0,py=0;
    BOOL show;
    if (s->closed || !s->ready || !s->webview || !s->controller) return;
    show=!s->finished && s->x>=0 && s->y>=0 && s->frame_width && s->frame_height &&
        (s->state==ASB_CONTROL_AGENT || s->state==ASB_CONTROL_USER);
    if (show) {
        double width=s->bounds.right,height=s->bounds.bottom-s->bar_height;
        double scale=fmin(width/s->frame_width,height/s->frame_height);
        px=((width-s->frame_width*scale)/2+s->x/65535.0*s->frame_width*scale)/s->dpi;
        py=(s->bar_height+(height-s->frame_height*scale)/2+s->y/65535.0*s->frame_height*scale)/s->dpi;
    }
    swprintf_s(json,ARRAYSIZE(json),
        L"{\"active\":%s,\"menu\":%s,\"showCursor\":%s,\"x\":%.3f,\"y\":%.3f,\"context\":%s}",
        active(s)?L"true":L"false",menu_visible(s)?L"true":L"false",show?L"true":L"false",px,py,s->context_json);
    s->webview->lpVtbl->PostWebMessageAsJson(s->webview,json);
    if (!menu_visible(s) && !s->fullscreen && !s->bar_height) leave(s);
    s->controller->lpVtbl->put_IsVisible(s->controller,menu_visible(s)||show||s->fullscreen||s->bar_height);
}

void agent_overlay_resize(AgentOverlay *s)
{
    ICoreWebView2Controller3 *scale=NULL;
    if (!s || s->closed || !s->render) return;
    GetClientRect(s->notify,&s->bounds);
    s->dpi=fmax(1.0,GetDpiForWindow(s->notify)/96.0);
    if (s->controller) {
        if (SUCCEEDED(s->controller->lpVtbl->QueryInterface(s->controller,&IID_ICoreWebView2Controller3,(void**)&scale))) {
            scale->lpVtbl->put_ShouldDetectMonitorScaleChanges(scale,FALSE);
            scale->lpVtbl->put_RasterizationScale(scale,s->dpi);
            scale->lpVtbl->put_BoundsMode(scale,COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
            scale->lpVtbl->Release(scale);
        }
        s->controller->lpVtbl->put_Bounds(s->controller,s->bounds);
        s->controller->lpVtbl->NotifyParentWindowPositionChanged(s->controller);
    }
    if (!IsIconic(s->notify)) update(s);
}

static void close_overlay(AgentOverlay *s)
{
    if (s->closed) return;
    leave(s);
    s->closed=TRUE;
    s->ready=FALSE;
    s->render=s->notify=NULL;
    if (s->webview && s->has_message_token) s->webview->lpVtbl->remove_WebMessageReceived(s->webview,s->message_token);
    s->has_message_token=FALSE;
    if (s->composition) s->composition->lpVtbl->put_RootVisualTarget(s->composition,NULL);
    if (s->controller) s->controller->lpVtbl->Close(s->controller);
    if (s->target) s->target->lpVtbl->SetRoot(s->target,NULL);
    if (s->device) s->device->lpVtbl->Commit(s->device);
    if (s->webview) { s->webview->lpVtbl->Release(s->webview);s->webview=NULL; }
    if (s->environment) { s->environment->lpVtbl->Release(s->environment);s->environment=NULL; }
    if (s->controller) { s->controller->lpVtbl->Release(s->controller);s->controller=NULL; }
    if (s->composition) { s->composition->lpVtbl->Release(s->composition);s->composition=NULL; }
    if (s->visual) { s->visual->lpVtbl->Release(s->visual);s->visual=NULL; }
    if (s->target) { s->target->lpVtbl->Release(s->target);s->target=NULL; }
    if (s->device) { s->device->lpVtbl->Release(s->device);s->device=NULL; }
}

static BOOL refresh_context(AgentOverlay *s,BOOL force)
{
    ULONGLONG now=GetTickCount64();
    if (!force && now<s->context_check) return FALSE;
    s->context_check=now+100;
    AsbInputStatus context;
    asb_input_context(s->vm_id,&context);
    wchar_t json[4096];
    JsonBuilder builder;
    jb_init(&builder,json,ARRAYSIZE(json));
    jb_object_begin(&builder);
    jb_int(&builder,L"work_id",(int)context.work_id);
    jb_string(&builder,L"identity",context.identity);
    jb_string(&builder,L"vendor",context.vendor);
    jb_string(&builder,L"model",context.model);
    jb_string(&builder,L"purpose",context.purpose);
    jb_object_end(&builder);
    if (!wcscmp(json,s->context_json)) return FALSE;
    wcscpy_s(s->context_json,ARRAYSIZE(s->context_json),json);
    s->work_id=context.work_id;
    return TRUE;
}

static void layout_rect(AgentOverlay *s,const wchar_t *json,const wchar_t *xkey,const wchar_t *ykey,
    const wchar_t *wkey,const wchar_t *hkey,RECT *out)
{
    int x,y,width,height;
    SetRectEmpty(out);
    if (json_get_int(json,xkey,&x) && json_get_int(json,ykey,&y) &&
        json_get_int(json,wkey,&width) && json_get_int(json,hkey,&height) &&
        x>=0 && y>=0 && width>0 && height>0 && width<=s->bounds.right/s->dpi && height<=s->bounds.bottom/s->dpi &&
        x<=s->bounds.right/s->dpi-width+2 && y<=s->bounds.bottom/s->dpi-height+2) {
        SetRect(out,(int)lround(x*s->dpi),(int)lround(y*s->dpi),
            (int)lround((x+width)*s->dpi),(int)lround((y+height)*s->dpi));
    }
}

static void layout(AgentOverlay *s,const wchar_t *json)
{
    BOOL light;
    if (s->bar_height && json_get_bool(json,L"light",&light) && light!=s->light) {
        BOOL dark=!light;
        RECT bar={0,0,s->bounds.right,s->bar_height};
        s->light=light;
        DwmSetWindowAttribute(s->notify,DWMWA_USE_IMMERSIVE_DARK_MODE,&dark,sizeof(dark));
        RedrawWindow(s->notify,&bar,NULL,RDW_INVALIDATE|RDW_FRAME|RDW_NOCHILDREN);
    }
    layout_rect(s,json,L"x",L"y",L"width",L"height",&s->menu_bounds);
    SetRectEmpty(&s->toolbar_bounds);SetRectEmpty(&s->options_bounds);SetRectEmpty(&s->submenu_bounds);
    s->submenu_option=0;
    if (s->fullscreen || s->bar_height) {
        json_get_int(json,L"submenu",&s->submenu_option);
        layout_rect(s,json,L"fx",L"fy",L"fw",L"fh",&s->toolbar_bounds);
        layout_rect(s,json,L"ox",L"oy",L"ow",L"oh",&s->options_bounds);
        layout_rect(s,json,L"sx",L"sy",L"sw",L"sh",&s->submenu_bounds);
        if (s->fullscreen) s->fullscreen_layout_ready=TRUE;
    }
}

static HRESULT STDMETHODCALLTYPE message_invoke(ICoreWebView2WebMessageReceivedEventHandler *self,
    ICoreWebView2 *sender,ICoreWebView2WebMessageReceivedEventArgs *args)
{
    AgentOverlay *s=((WebView2Callback*)self)->state;
    LPWSTR text=NULL,source=NULL;
    (void)sender;
    if (s->closed) return S_OK;
    if (FAILED(args->lpVtbl->get_Source(args,&source)) || !source || _wcsicmp(source,s->url)) {
        CoTaskMemFree(source);
        return S_OK;
    }
    CoTaskMemFree(source);
    if (FAILED(args->lpVtbl->TryGetWebMessageAsString(args,&text))) return S_OK;
    if (!wcscmp(text,L"ready")) {
        s->ready=TRUE;
        s->enabled=s->checked=0;
        agent_overlay_resize(s);
        PostMessageW(s->notify,s->options_message,(WPARAM)-1,0);
    } else if (!IsRectEmpty(&s->toolbar_bounds) && !wcscmp(text,L"viewer_options"))
        PostMessageW(s->notify,s->options_message,(WPARAM)-1,0);
    else if (!IsRectEmpty(&s->toolbar_bounds) && !wcsncmp(text,L"viewer_option:",14)) {
        wchar_t *end;
        unsigned long option=wcstoul(text+14,&end,10);
        if (text[14]>=L'0' && text[14]<=L'9' && !*end &&
            (option<=18 || (option<=USHRT_MAX && !IsRectEmpty(&s->submenu_bounds))))
            PostMessageW(s->notify,s->options_message,option,0);
    }
    else if (!wcscmp(text,L"take_control") && active(s)) {
        s->state=ASB_CONTROL_USER;
        s->waiting=TRUE;
        update(s);
        PostMessageW(s->notify,s->take_message,ASB_INPUT_USER_REVOKE,s->work_id);
    } else if (!wcscmp(text,L"return_control") && menu_visible(s) && s->waiting) {
        PostMessageW(s->notify,s->take_message,ASB_INPUT_USER_GRANT,s->work_id);
    } else if (!wcscmp(text,L"stop_agent") && menu_visible(s)) {
        s->state=ASB_CONTROL_USER;
        s->finished=TRUE;
        s->waiting=FALSE;
        update(s);
        PostMessageW(s->notify,s->take_message,ASB_INPUT_USER_CANCEL,s->work_id);
    } else if (!wcsncmp(text,L"layout:",7)) layout(s,text+7);
    CoTaskMemFree(text);
    return S_OK;
}

static const ICoreWebView2WebMessageReceivedEventHandlerVtbl message_vtable={
    message_qi,message_addref,message_release,message_invoke
};

static HRESULT STDMETHODCALLTYPE ctrl_invoke(ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *self,
    HRESULT result,ICoreWebView2CompositionController *composition)
{
    AgentOverlay *s=((WebView2Callback*)self)->state;
    ICoreWebView2Controller2 *transparent=NULL;
    ICoreWebView2Controller4 *drops=NULL;
    ICoreWebView2Settings *settings=NULL;
    ICoreWebView2Settings3 *accelerators=NULL;
    COREWEBVIEW2_COLOR color={0};
    HRESULT hr;
    if (s->closed) {
        ICoreWebView2Controller *controller=NULL;
        if (composition && SUCCEEDED(composition->lpVtbl->QueryInterface(composition,&IID_ICoreWebView2Controller,(void**)&controller))) {
            controller->lpVtbl->Close(controller);
            controller->lpVtbl->Release(controller);
        }
        return S_OK;
    }
    if (FAILED(result) || !composition) { overlay_error(s,L"composition controller",result);return S_OK; }
    s->composition=composition;
    composition->lpVtbl->AddRef(composition);
    hr=composition->lpVtbl->QueryInterface(composition,&IID_ICoreWebView2Controller,(void**)&s->controller);
    if (FAILED(hr)) { overlay_error(s,L"base controller",hr);return S_OK; }
    s->controller->lpVtbl->put_IsVisible(s->controller,FALSE);
    hr=s->controller->lpVtbl->QueryInterface(s->controller,&IID_ICoreWebView2Controller2,(void**)&transparent);
    if (SUCCEEDED(hr)) {
        hr=transparent->lpVtbl->put_DefaultBackgroundColor(transparent,color);
        transparent->lpVtbl->Release(transparent);
    }
    if (SUCCEEDED(hr)) hr=s->controller->lpVtbl->get_CoreWebView2(s->controller,&s->webview);
    if (FAILED(hr)) { overlay_error(s,L"transparent controller",hr);close_overlay(s);return S_OK; }
    if (SUCCEEDED(s->webview->lpVtbl->get_Settings(s->webview,&settings))) {
        settings->lpVtbl->put_IsStatusBarEnabled(settings,FALSE);
        settings->lpVtbl->put_AreDefaultContextMenusEnabled(settings,FALSE);
        settings->lpVtbl->put_AreDevToolsEnabled(settings,FALSE);
        settings->lpVtbl->put_IsZoomControlEnabled(settings,FALSE);
        settings->lpVtbl->put_IsBuiltInErrorPageEnabled(settings,FALSE);
        settings->lpVtbl->put_AreDefaultScriptDialogsEnabled(settings,FALSE);
        if (SUCCEEDED(settings->lpVtbl->QueryInterface(settings,&IID_ICoreWebView2Settings3,(void**)&accelerators))) {
            accelerators->lpVtbl->put_AreBrowserAcceleratorKeysEnabled(accelerators,FALSE);
            accelerators->lpVtbl->Release(accelerators);
        }
        settings->lpVtbl->Release(settings);
    }
    if (SUCCEEDED(s->controller->lpVtbl->QueryInterface(s->controller,&IID_ICoreWebView2Controller4,(void**)&drops))) {
        drops->lpVtbl->put_AllowExternalDrop(drops,FALSE);
        drops->lpVtbl->Release(drops);
    }
    hr=webview2_register_message(s->webview,&message_vtable,s,state_addref,state_release,&s->message_token);
    s->has_message_token=SUCCEEDED(hr);
    if (SUCCEEDED(hr)) hr=composition->lpVtbl->put_RootVisualTarget(composition,s->visual);
    if (SUCCEEDED(hr)) hr=s->device->lpVtbl->Commit(s->device);
    agent_overlay_resize(s);
    if (SUCCEEDED(hr)) hr=s->webview->lpVtbl->Navigate(s->webview,s->url);
    if (FAILED(hr)) { overlay_error(s,L"content initialization",hr);close_overlay(s); }
    return S_OK;
}

static const ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandlerVtbl ctrl_vtable={
    ctrl_qi,ctrl_addref,ctrl_release,ctrl_invoke
};

static HRESULT STDMETHODCALLTYPE env_invoke(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *self,
    HRESULT result,ICoreWebView2Environment *environment)
{
    AgentOverlay *s=((WebView2Callback*)self)->state;
    ICoreWebView2Environment3 *env3=NULL;
    WebView2Callback *cb;
    HRESULT hr;
    if (s->closed) return S_OK;
    if (FAILED(result) || !environment) { overlay_error(s,L"environment",result);return S_OK; }
    s->environment=environment;environment->lpVtbl->AddRef(environment);
    hr=environment->lpVtbl->QueryInterface(environment,&IID_ICoreWebView2Environment3,(void**)&env3);
    if (FAILED(hr)) { overlay_error(s,L"composition environment",hr);return S_OK; }
    cb=webview2_callback_new(&ctrl_vtable,&IID_ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler,s,state_addref,state_release);
    if (!cb) { env3->lpVtbl->Release(env3);return E_OUTOFMEMORY; }
    hr=env3->lpVtbl->CreateCoreWebView2CompositionController(env3,s->notify,
        (ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler*)cb);
    webview2_callback_release(cb);
    env3->lpVtbl->Release(env3);
    if (FAILED(hr)) overlay_error(s,L"controller creation",hr);
    return S_OK;
}

static const ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl env_vtable={
    env_qi,env_addref,env_release,env_invoke
};

AgentOverlay *agent_overlay_create(HWND render,HWND notify,UINT take_message,UINT options_message,UINT64 vm_id)
{
    typedef HRESULT (STDAPICALLTYPE *CreateEnvironment)(PCWSTR,PCWSTR,ICoreWebView2EnvironmentOptions*,
        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    AgentOverlay *s=(AgentOverlay*)calloc(1,sizeof(*s));
    WebView2Callback *cb;
    CreateEnvironment create;
    wchar_t path[MAX_PATH],base[MAX_PATH],profile[MAX_PATH],*slash;
    HRESULT hr;
    if (!s) return NULL;
    s->refs=1;
    s->vm_id=vm_id;
    s->render=render;s->notify=notify;s->take_message=take_message;
    s->options_message=options_message;
    s->state=s->x=s->y=-1;s->finished=TRUE;s->dpi=1;
    wcscpy_s(s->context_json,ARRAYSIZE(s->context_json),L"{}");
    hr=asb_dcomp_create_root(notify,&s->device,&s->target,&s->visual);
    if (FAILED(hr)) { overlay_error(s,L"DirectComposition initialization",hr);agent_overlay_destroy(s);return NULL; }
    DWORD length=GetModuleFileNameW(NULL,path,ARRAYSIZE(path)),url_length=ARRAYSIZE(s->url);
    if (!length || length>=ARRAYSIZE(path)) { agent_overlay_destroy(s);return NULL; }
    slash=wcsrchr(path,L'\\');
    if (!slash || wcscpy_s(slash+1,ARRAYSIZE(path)-(slash+1-path),L"web\\agent-overlay.html") ||
        FAILED(UrlCreateFromPathW(path,s->url,&url_length,0))) { agent_overlay_destroy(s);return NULL; }
    wcscpy_s(slash+1,ARRAYSIZE(path)-(slash+1-path),L"WebView2Loader.dll");
    AcquireSRWLockExclusive(&g_loader_lock);
    if (!g_loader) g_loader=LoadLibraryW(path);
    create=g_loader?(CreateEnvironment)GetProcAddress(g_loader,"CreateCoreWebView2EnvironmentWithOptions"):NULL;
    ReleaseSRWLockExclusive(&g_loader_lock);
    if (!create) { agent_overlay_destroy(s);return NULL; }
    if (!GetEnvironmentVariableW(L"ProgramData",base,ARRAYSIZE(base))) wcscpy_s(base,ARRAYSIZE(base),L"C:\\ProgramData");
    swprintf_s(profile,ARRAYSIZE(profile),L"%s\\AppSandbox\\AgentOverlayWebView2Data",base);
    cb=webview2_callback_new(&env_vtable,&IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,s,state_addref,state_release);
    if (!cb) { agent_overlay_destroy(s);return NULL; }
    hr=create(NULL,profile,NULL,(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*)cb);
    webview2_callback_release(cb);
    if (FAILED(hr)) { overlay_error(s,L"environment creation",hr);agent_overlay_destroy(s);return NULL; }
    return s;
}

void agent_overlay_destroy(AgentOverlay *s)
{
    if (!s) return;
    close_overlay(s);
    state_release(s);
}

BOOL agent_overlay_open_files(AgentOverlay *s,const AsbHeadlessTarget *target)
{
    return s && !s->closed && asb_file_explorer_show(s->notify,s->environment,target);
}

void agent_overlay_update(AgentOverlay *s,int state,int x,int y,UINT width,UINT height,BOOL waiting,BOOL finished)
{
    BOOL changed;
    if (!s || s->closed) return;
    changed=refresh_context(s,s->state!=state || s->finished!=!!finished);
    if (s->state==state && s->x==x && s->y==y && s->frame_width==width && s->frame_height==height &&
        s->waiting==!!waiting && s->finished==!!finished && !changed) return;
    s->state=state;s->x=x;s->y=y;s->frame_width=width;s->frame_height=height;
    s->waiting=!!waiting;s->finished=!!finished;
    update(s);
}

static BOOL on_viewer_controls(AgentOverlay *s,POINT point)
{
    return PtInRect(&s->toolbar_bounds,point) || PtInRect(&s->options_bounds,point) || PtInRect(&s->submenu_bounds,point);
}

BOOL agent_overlay_hit_test(AgentOverlay *s,POINT point)
{
    return s && !s->closed && s->ready && ((menu_visible(s) && PtInRect(&s->menu_bounds,point)) ||
        on_viewer_controls(s,point));
}

void agent_overlay_viewer_options(AgentOverlay *s,UINT enabled,UINT checked,BOOL windowsGuest)
{
    wchar_t json[256];
    JsonBuilder jb;
    if (!agent_overlay_is_ready(s) || (enabled==s->enabled && checked==s->checked)) return;
    jb_init(&jb,json,ARRAYSIZE(json));
    jb_object_begin(&jb);
    jb_string(&jb,L"type",L"viewer_options");
    jb_int(&jb,L"enabled",enabled);
    jb_int(&jb,L"checked",checked);
    jb_bool(&jb,L"windowsGuest",windowsGuest);
    if (!s->enabled) {
        jb_array_begin(&jb,L"toolbar");
        for (int i=0;i<ARRAYSIZE(asb_viewer_toolbar_order);i++) {
            wchar_t value[16];
            swprintf_s(value,ARRAYSIZE(value),L"%s%u",i?L",":L"",asb_viewer_toolbar_order[i]);
            jb_append(&jb,value);
        }
        jb_array_end(&jb);
    }
    jb_object_end(&jb);
    if (SUCCEEDED(s->webview->lpVtbl->PostWebMessageAsJson(s->webview,json))) {
        s->enabled=enabled;
        s->checked=checked;
    }
}

BOOL agent_overlay_submenu_open(AgentOverlay *s,UINT option)
{
    return agent_overlay_is_ready(s) && s->submenu_option==(int)option && !IsRectEmpty(&s->submenu_bounds);
}

void agent_overlay_submenu(AgentOverlay *s, UINT option, HMENU menu)
{
    if (!agent_overlay_submenu_open(s,option)) return;
    int count = GetMenuItemCount(menu);
    if (count < 0) return;
    wchar_t label[540];
    size_t capacity = 64 + count * (6 * ARRAYSIZE(label) + 80);
    wchar_t *json = malloc(capacity * sizeof(*json));
    if (!json) return;
    JsonBuilder jb;
    jb_init(&jb, json, capacity);
    jb_object_begin(&jb);
    jb_string(&jb, L"type", L"viewer_submenu");
    jb_int(&jb, L"option", option);
    jb_array_begin(&jb, L"items");
    for (int i = 0; i < count; ++i) {
        MENUITEMINFOW item = {sizeof(item)};
        item.fMask = MIIM_STRING | MIIM_STATE | MIIM_ID;
        item.dwTypeData = label;
        item.cch = ARRAYSIZE(label);
        label[0] = 0;
        if (!GetMenuItemInfoW(menu, i, TRUE, &item)) continue;
        if (jb.count) jb_append(&jb, L",");
        jb_object_begin(&jb);
        jb_string(&jb, L"label", label);
        if (item.wID) {
            jb_int(&jb, L"command", item.wID);
            if (item.fState & MFS_DISABLED) jb_bool(&jb, L"disabled", TRUE);
        }
        if (item.fState & MFS_CHECKED) jb_bool(&jb, L"checked", TRUE);
        jb_object_end(&jb);
    }
    jb_array_end(&jb);
    jb_object_end(&jb);
    s->webview->lpVtbl->PostWebMessageAsJson(s->webview, json);
    free(json);
}

BOOL agent_overlay_is_ready(AgentOverlay *s)
{
    return s && s->ready && !s->closed;
}

BOOL agent_overlay_light(AgentOverlay *s)
{
    return s && s->light;
}

/* Keep WebView responsible for all controls and input. Only its hidden
 * fullscreen toolbar can be removed from DirectComposition. */
BOOL agent_overlay_detach_fullscreen(AgentOverlay *s,BOOL supported)
{
    if (!agent_overlay_is_ready(s)) return FALSE;
    BOOL detach=supported && s->fullscreen && s->fullscreen_layout_ready &&
        s->finished && !s->waiting && !s->detach_failed &&
        IsRectEmpty(&s->toolbar_bounds) && IsRectEmpty(&s->options_bounds) &&
        IsRectEmpty(&s->submenu_bounds);
    if (detach!=s->detached) {
        ULONGLONG now=GetTickCount64();
        if (!detach && now<s->reattach_at) return FALSE;
        HRESULT hr=s->target->lpVtbl->SetRoot(s->target,detach?NULL:s->visual);
        if (SUCCEEDED(hr)) hr=s->device->lpVtbl->Commit(s->device);
        if (FAILED(hr)) {
            if (!s->detach_failed) overlay_error(s,L"fullscreen visual",hr);
            s->detach_failed=TRUE;
            /* A failed Commit may still have queued SetRoot. Restore on the
             * next pass and keep retrying while the visual is unavailable. */
            s->detached=TRUE;
            s->reattach_at=now+250;
            return FALSE;
        }
        s->detached=detach;
        s->reattach_at=0;
    }
    return s->detached;
}

void agent_overlay_set_layout(AgentOverlay *s,BOOL fullscreen,int height,int inset,int caption)
{
    wchar_t name[300],json[2048];
    JsonBuilder jb;
    if (!agent_overlay_is_ready(s)) return;
    s->fullscreen=fullscreen;
    s->fullscreen_layout_ready=FALSE;
    s->fullscreen_zone=0;
    s->bar_height=height;
    s->submenu_option=0;
    SetRectEmpty(&s->toolbar_bounds);
    SetRectEmpty(&s->options_bounds);
    SetRectEmpty(&s->submenu_bounds);
    double dpi=fmax(1.0,GetDpiForWindow(s->notify)/96.0);
    GetWindowTextW(s->notify,name,ARRAYSIZE(name));
    jb_init(&jb,json,ARRAYSIZE(json));
    jb_object_begin(&jb);
    jb_string(&jb,L"type",L"viewer_layout");
    jb_string(&jb,L"name",name);
    jb_int(&jb,L"height",(int)lround(height/dpi));
    jb_int(&jb,L"inset",(int)lround(inset/dpi));
    jb_int(&jb,L"caption",(int)ceil(caption/dpi));
    jb_bool(&jb,L"fullscreen",fullscreen);
    jb_object_end(&jb);
    s->webview->lpVtbl->PostWebMessageAsJson(s->webview,json);
}

static void fullscreen_pointer(AgentOverlay *s,POINT point,BOOL pressed)
{
    int zone=0;
    wchar_t json[80];
    if (!s->fullscreen || !s->ready || s->closed) return;
    if (!pressed && GetForegroundWindow()==s->notify) {
        if (on_viewer_controls(s,point)) zone=1;
        else if (point.x>=s->bounds.right*0.35 && point.x<s->bounds.right*0.65 && point.y>=0 && point.y<60*s->dpi)
            zone=point.y<=7*s->dpi?2:1;
    }
    if (zone==s->fullscreen_zone) return;
    s->fullscreen_zone=zone;
    swprintf_s(json,ARRAYSIZE(json),L"{\"type\":\"fullscreen_pointer\",\"zone\":%d}",zone);
    s->webview->lpVtbl->PostWebMessageAsJson(s->webview,json);
}

void agent_overlay_pointer_activity(AgentOverlay *s)
{
    POINT point;
    if (!s || !menu_visible(s) || !GetCursorPos(&point)) return;
    if (s->pointer_known && point.x==s->pointer.x && point.y==s->pointer.y) return;
    s->pointer=point;s->pointer_known=TRUE;
    ULONGLONG now=GetTickCount64();
    if (now<s->pointer_next) return;
    s->pointer_next=now+50;
    s->webview->lpVtbl->PostWebMessageAsJson(s->webview,L"{\"type\":\"pointer_activity\"}");
}

UINT32 agent_overlay_work_id(AgentOverlay *s)
{
    if (!s) return 0;
    refresh_context(s,TRUE);
    return s->work_id;
}

BOOL agent_overlay_mouse(AgentOverlay *s,UINT message,WPARAM keys,LPARAM position)
{
    POINT point={(SHORT)LOWORD(position),(SHORT)HIWORD(position)};
    const wchar_t *kind;
    int button=-1,delta=0;
    BOOL down=FALSE,up=FALSE,hit;
    UINT bit=0;
    wchar_t json[256];
    TRACKMOUSEEVENT track;
    if (!s) return FALSE;
    switch (message) {
    case WM_MOUSEMOVE:case WM_MOUSELEAVE:case WM_LBUTTONDOWN:case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:case WM_RBUTTONUP:case WM_MBUTTONDOWN:case WM_MBUTTONUP:
    case WM_MOUSEWHEEL:case WM_MOUSEHWHEEL:break;
    default:return FALSE;
    }
    if (message==WM_MOUSEWHEEL || message==WM_MOUSEHWHEEL) ScreenToClient(s->notify,&point);
    HWND target=point.y<s->bar_height?s->notify:s->render;
    if (message==WM_MOUSEMOVE || message==WM_LBUTTONDOWN || message==WM_RBUTTONDOWN || message==WM_MBUTTONDOWN ||
        message==WM_LBUTTONUP || message==WM_RBUTTONUP || message==WM_MBUTTONUP)
        fullscreen_pointer(s,point,(keys&(MK_LBUTTON|MK_RBUTTON|MK_MBUTTON))!=0 && !agent_overlay_hit_test(s,point));
    switch (message) {
    case WM_MOUSEMOVE:kind=L"move";break;
    case WM_LBUTTONDOWN:kind=L"down";button=0;down=TRUE;break;
    case WM_LBUTTONUP:kind=L"up";button=0;up=TRUE;break;
    case WM_RBUTTONDOWN:kind=L"down";button=2;down=TRUE;break;
    case WM_RBUTTONUP:kind=L"up";button=2;up=TRUE;break;
    case WM_MBUTTONDOWN:kind=L"down";button=1;down=TRUE;break;
    case WM_MBUTTONUP:kind=L"up";button=1;up=TRUE;break;
    case WM_MOUSEWHEEL:kind=L"wheel";delta=(SHORT)HIWORD(keys);break;
    case WM_MOUSEHWHEEL:kind=L"hwheel";delta=(SHORT)HIWORD(keys);break;
    case WM_MOUSELEAVE:point.x=point.y=-1;fullscreen_pointer(s,point,FALSE);leave(s);return FALSE;
    default:return FALSE;
    }
    if (button>=0) bit=1u<<button;
    hit=agent_overlay_hit_test(s,point);
    if (up && (s->mouse_buttons&bit)) {
        s->mouse_buttons&=~bit;
        if (!s->mouse_buttons && (GetCapture()==s->notify || GetCapture()==s->render)) ReleaseCapture();
        if (!hit) { leave(s);return TRUE; }
    } else if (!hit) {
        leave(s);
        if (down && (!IsRectEmpty(&s->options_bounds) || !IsRectEmpty(&s->submenu_bounds)))
            agent_overlay_cancel_input(s);
        return FALSE;
    }
    if (down) {
        s->mouse_buttons|=bit;
        SetCapture(target);
    }
    swprintf_s(json,ARRAYSIZE(json),L"{\"type\":\"input\",\"kind\":\"%s\",\"x\":%.3f,\"y\":%.3f,\"button\":%d,\"delta\":%d}",
        kind,point.x/s->dpi,point.y/s->dpi,button,delta);
    s->webview->lpVtbl->PostWebMessageAsJson(s->webview,json);
    s->hovered=TRUE;
    track.cbSize=sizeof(track);track.dwFlags=TME_LEAVE;track.dwHoverTime=0;
    track.hwndTrack=target;
    TrackMouseEvent(&track);
    return TRUE;
}

void agent_overlay_cancel_input(AgentOverlay *s)
{
    if (!s) return;
    POINT outside={-1,-1};fullscreen_pointer(s,outside,FALSE);
    leave(s);
    if (s->mouse_buttons && (GetCapture()==s->notify || GetCapture()==s->render)) ReleaseCapture();
    s->mouse_buttons=0;
    if (s->webview) s->webview->lpVtbl->PostWebMessageAsJson(s->webview,L"{\"type\":\"input\",\"kind\":\"cancel\"}");
}
