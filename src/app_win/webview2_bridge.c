/*
 * webview2_bridge.c — WebView2 hosting in pure C via COM vtables.
 *
 * Loads WebView2Loader.dll dynamically. Implements the three required
 * COM callback interfaces as plain C structs with vtables.
 */

#include "webview2_bridge.h"
#include "api_json.h"
#include "ui.h"
#include "dcomp_c.h"
#include <shlwapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "shlwapi.lib")

/* We need the WebView2 COM interface definitions.
   The header uses MIDL_INTERFACE which expands to plain vtable structs in C. */
#include "WebView2.h"

WebView2Callback *webview2_callback_new(const void *vtable,const IID *iid,void *state,void (*retain)(void *),void (*release)(void *))
{
    WebView2Callback *cb=(WebView2Callback*)calloc(1,sizeof(*cb));
    if (!cb) return NULL;
    cb->lpVtbl=vtable;
    cb->iid=iid;
    cb->refs=1;
    cb->state=state;
    cb->release=release;
    if (retain) retain(state);
    return cb;
}

HRESULT webview2_callback_query(WebView2Callback *cb,REFIID iid,void **out)
{
    if (!out) return E_POINTER;
    *out=NULL;
    if (IsEqualIID(iid,&IID_IUnknown) || IsEqualIID(iid,cb->iid)) {
        *out=cb;
        InterlockedIncrement(&cb->refs);
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG webview2_callback_addref(WebView2Callback *cb)
{
    return InterlockedIncrement(&cb->refs);
}

ULONG webview2_callback_release(WebView2Callback *cb)
{
    LONG refs=InterlockedDecrement(&cb->refs);
    if (!refs) {
        if (cb->release) cb->release(cb->state);
        free(cb);
    }
    return refs;
}


HRESULT webview2_configure_controller(ICoreWebView2Controller *controller,BOOL context_menus,ICoreWebView2 **out)
{
    HRESULT hr=controller->lpVtbl->get_CoreWebView2(controller,out);
    if (FAILED(hr) || !*out) return FAILED(hr)?hr:E_FAIL;
    ICoreWebView2Settings *settings=NULL;
    if (SUCCEEDED((*out)->lpVtbl->get_Settings(*out,&settings)) && settings) {
        settings->lpVtbl->put_AreDevToolsEnabled(settings,FALSE);
        settings->lpVtbl->put_IsStatusBarEnabled(settings,FALSE);
        settings->lpVtbl->put_AreDefaultContextMenusEnabled(settings,context_menus);
        settings->lpVtbl->Release(settings);
    }
    return S_OK;
}

HRESULT webview2_register_message(ICoreWebView2 *web,const void *vtable,void *state,
    void (*retain)(void *),void (*release)(void *),EventRegistrationToken *token)
{
    WebView2Callback *cb=webview2_callback_new(vtable,&IID_ICoreWebView2WebMessageReceivedEventHandler,state,retain,release);
    if (!cb) return E_OUTOFMEMORY;
    HRESULT hr=web->lpVtbl->add_WebMessageReceived(web,(ICoreWebView2WebMessageReceivedEventHandler *)cb,token);
    webview2_callback_release(cb);return hr;
}

void webview2_resize_controller(ICoreWebView2Controller *controller,HWND parent)
{
    if (!controller || !parent) return;
    RECT bounds;GetClientRect(parent,&bounds);
    controller->lpVtbl->put_Bounds(controller,bounds);
}

/* ---- Dynamic loading of WebView2Loader.dll ---- */

typedef HRESULT (STDAPICALLTYPE *PFN_CreateCoreWebView2EnvironmentWithOptions)(
    PCWSTR browserExecutableFolder,
    PCWSTR userDataFolder,
    ICoreWebView2EnvironmentOptions *options,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler);

typedef HRESULT (STDAPICALLTYPE *PFN_GetAvailableCoreWebView2BrowserVersionString)(
    PCWSTR browserExecutableFolder,
    LPWSTR *versionInfo);

static PFN_CreateCoreWebView2EnvironmentWithOptions pfnCreateEnv;
static PFN_GetAvailableCoreWebView2BrowserVersionString pfnGetVersion;
static HMODULE g_wv2_module;

/* ---- Global state ---- */

static ICoreWebView2 *g_webview;
static ICoreWebView2Controller *g_controller;
static ICoreWebView2CompositionController *g_composition;
static AsbDCompDevice *g_device;
static AsbDCompTarget *g_target;
static IUnknown *g_visual;
static HWND g_parent_hwnd;
static HINSTANCE g_hInstance;
static BOOL g_ready;
static BOOL g_context_menu_registered;
static EventRegistrationToken g_context_menu_token;

/* Message queue for messages sent before WebView2 is ready */
#define MAX_QUEUED 64
static wchar_t *g_queue[MAX_QUEUED];
static int g_queue_count;

/* ---- Forward declarations ---- */

static WebView2MessageCallback g_message_callback;

void webview2_set_message_callback(WebView2MessageCallback cb) {
    g_message_callback = cb;
}

/* ---- COM callback: Environment Created ---- */

WEBVIEW2_CALLBACK_METHODS(EnvH,ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)

/* Forward: controller handler creation */
static HRESULT STDMETHODCALLTYPE EnvH_Invoke(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This,
    HRESULT errorCode, ICoreWebView2Environment *env);

static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl g_envVtbl = {
    EnvH_qi, EnvH_addref, EnvH_release, EnvH_Invoke
};

/* ---- COM callback: Controller Created ---- */

WEBVIEW2_CALLBACK_METHODS(CtrlH,ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)

static HRESULT STDMETHODCALLTYPE CtrlH_Invoke(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This,
    HRESULT errorCode, ICoreWebView2Controller *controller);

static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl g_ctrlVtbl = {
    CtrlH_qi, CtrlH_addref, CtrlH_release, CtrlH_Invoke
};

/* ---- COM callback: WebMessage Received ---- */

WEBVIEW2_CALLBACK_METHODS(MsgH,ICoreWebView2WebMessageReceivedEventHandler)

static HRESULT STDMETHODCALLTYPE MsgH_Invoke(
    ICoreWebView2WebMessageReceivedEventHandler *This,
    ICoreWebView2 *sender, ICoreWebView2WebMessageReceivedEventArgs *args)
{
    LPWSTR json = NULL;
    (void)This; (void)sender;

    if (SUCCEEDED(args->lpVtbl->get_WebMessageAsJson(args, &json)) && json) {
        if (g_message_callback)
            g_message_callback(json);
        CoTaskMemFree(json);
    }
    return S_OK;
}

static ICoreWebView2WebMessageReceivedEventHandlerVtbl g_msgVtbl = {
    MsgH_qi, MsgH_addref, MsgH_release, MsgH_Invoke
};

typedef struct {
    ICoreWebView2ContextMenuRequestedEventArgs *args;
    ICoreWebView2Deferral *deferral;
    ICoreWebView2Environment9 *environment;
} ContextMenuRequest;

static void environment_retain(void *state) { IUnknown *env=state;env->lpVtbl->AddRef(env); }
static void environment_release(void *state) { IUnknown *env=state;env->lpVtbl->Release(env); }

static void menu_request_complete(ContextMenuRequest *request)
{
    ICoreWebView2Deferral *deferral=request->deferral;
    request->deferral=NULL;
    if (deferral) {
        deferral->lpVtbl->Complete(deferral);
        deferral->lpVtbl->Release(deferral);
    }
}

static void menu_request_release(void *state)
{
    ContextMenuRequest *request=state;
    menu_request_complete(request);
    request->args->lpVtbl->Release(request->args);
    environment_release(request->environment);
    free(request);
}

WEBVIEW2_CALLBACK_METHODS(MenuSelected,ICoreWebView2CustomItemSelectedEventHandler)
static HRESULT STDMETHODCALLTYPE MenuSelected_Invoke(ICoreWebView2CustomItemSelectedEventHandler *self,ICoreWebView2ContextMenuItem *sender,IUnknown *args)
{
    (void)sender;(void)args;
    if (g_webview && g_ready) webview2_post(((WebView2Callback *)self)->state);
    return S_OK;
}
static ICoreWebView2CustomItemSelectedEventHandlerVtbl g_menuSelectedVtbl={MenuSelected_qi,MenuSelected_addref,MenuSelected_release,MenuSelected_Invoke};

static HRESULT menu_create_item(ICoreWebView2Environment9 *environment,const wchar_t *id,const wchar_t *action,const wchar_t *label,ICoreWebView2ContextMenuItem **item)
{
    HRESULT hr=environment->lpVtbl->CreateContextMenuItem(environment,label,NULL,COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND,item);
    if (FAILED(hr)) return hr;
    wchar_t message[512];JsonBuilder jb;jb_init(&jb,message,ARRAYSIZE(message));jb_object_begin(&jb);
    jb_string(&jb,L"type",L"vmContextAction");jb_string(&jb,L"vmId",id);jb_string(&jb,L"menuAction",action);jb_object_end(&jb);
    wchar_t *copy=_wcsdup(message);
    if (!copy) return E_OUTOFMEMORY;
    WebView2Callback *cb=webview2_callback_new(&g_menuSelectedVtbl,&IID_ICoreWebView2CustomItemSelectedEventHandler,copy,NULL,free);
    if (!cb) { free(copy);return E_OUTOFMEMORY; }
    EventRegistrationToken token;
    hr=(*item)->lpVtbl->add_CustomItemSelected(*item,(ICoreWebView2CustomItemSelectedEventHandler *)cb,&token);
    webview2_callback_release(cb);
    return hr;
}

WEBVIEW2_CALLBACK_METHODS(MenuResult,ICoreWebView2ExecuteScriptCompletedHandler)
static HRESULT STDMETHODCALLTYPE MenuResult_Invoke(ICoreWebView2ExecuteScriptCompletedHandler *self,HRESULT hr,LPCWSTR result)
{
    ContextMenuRequest *request=((WebView2Callback *)self)->state;
    ApiJsonToken tokens[128];ApiJson json;wchar_t id[64];
    if (SUCCEEDED(hr) && result && api_json_parse(&json,result,tokens,ARRAYSIZE(tokens)) && tokens[0].type==API_JSON_OBJECT &&
        api_json_string(&json,api_json_field(&json,0,L"vmId"),id,ARRAYSIZE(id))) {
        int array=api_json_field(&json,0,L"items");
        ICoreWebView2ContextMenuItem *custom[8]={0};unsigned count=0;
        ICoreWebView2ContextMenuItemCollection *items=NULL;
        hr=E_INVALIDARG;
        if (array>=0 && tokens[array].type==API_JSON_ARRAY) {
            hr=S_OK;
            for (int i=array+1;i<tokens[array].next;i=tokens[i].next) {
                wchar_t action[64],label[128];
                if (count>=ARRAYSIZE(custom) || tokens[i].type!=API_JSON_OBJECT ||
                    !api_json_string(&json,api_json_field(&json,i,L"action"),action,ARRAYSIZE(action)) ||
                    !api_json_string(&json,api_json_field(&json,i,L"label"),label,ARRAYSIZE(label))) { hr=E_INVALIDARG;break; }
                hr=menu_create_item(request->environment,id,action,label,&custom[count]);
                ++count;if (FAILED(hr)) break;
            }
        }
        if (SUCCEEDED(hr) && count) {
            UINT32 old_count=0;
            hr=request->args->lpVtbl->get_MenuItems(request->args,&items);
            if (SUCCEEDED(hr)) hr=items->lpVtbl->get_Count(items,&old_count);
            while (SUCCEEDED(hr) && old_count) hr=items->lpVtbl->RemoveValueAtIndex(items,--old_count);
            for (unsigned i=0;SUCCEEDED(hr) && i<count;++i) hr=items->lpVtbl->InsertValueAtIndex(items,i,custom[i]);
        }
        if (FAILED(hr) || !count) request->args->lpVtbl->put_Handled(request->args,TRUE);
        if (items) items->lpVtbl->Release(items);
        for (unsigned i=0;i<count;++i) if (custom[i]) custom[i]->lpVtbl->Release(custom[i]);
    }
    menu_request_complete(request);
    return S_OK;
}
static ICoreWebView2ExecuteScriptCompletedHandlerVtbl g_menuResultVtbl={MenuResult_qi,MenuResult_addref,MenuResult_release,MenuResult_Invoke};

WEBVIEW2_CALLBACK_METHODS(ContextMenu,ICoreWebView2ContextMenuRequestedEventHandler)
static HRESULT STDMETHODCALLTYPE ContextMenu_Invoke(ICoreWebView2ContextMenuRequestedEventHandler *self,ICoreWebView2 *sender,ICoreWebView2ContextMenuRequestedEventArgs *args)
{
    ContextMenuRequest *request=calloc(1,sizeof(*request));if (!request) return S_OK;
    if (FAILED(args->lpVtbl->GetDeferral(args,&request->deferral))) { free(request);return S_OK; }
    request->args=args;args->lpVtbl->AddRef(args);
    request->environment=((WebView2Callback *)self)->state;environment_retain(request->environment);
    WebView2Callback *cb=webview2_callback_new(&g_menuResultVtbl,&IID_ICoreWebView2ExecuteScriptCompletedHandler,request,NULL,menu_request_release);
    if (!cb) { menu_request_release(request);return S_OK; }
    sender->lpVtbl->ExecuteScript(sender,L"typeof takeVmContextItems === 'function' ? takeVmContextItems() : null",(ICoreWebView2ExecuteScriptCompletedHandler *)cb);
    webview2_callback_release(cb);
    return S_OK;
}
static ICoreWebView2ContextMenuRequestedEventHandlerVtbl g_contextMenuVtbl={ContextMenu_qi,ContextMenu_addref,ContextMenu_release,ContextMenu_Invoke};

static void register_context_menu(ICoreWebView2 *webview)
{
    ICoreWebView2_11 *web11=NULL;ICoreWebView2_2 *web2=NULL;
    ICoreWebView2Environment *environment=NULL;ICoreWebView2Environment9 *env9=NULL;
    if (SUCCEEDED(webview->lpVtbl->QueryInterface(webview,&IID_ICoreWebView2_11,(void **)&web11)) &&
        SUCCEEDED(webview->lpVtbl->QueryInterface(webview,&IID_ICoreWebView2_2,(void **)&web2)) &&
        SUCCEEDED(web2->lpVtbl->get_Environment(web2,&environment)) &&
        SUCCEEDED(environment->lpVtbl->QueryInterface(environment,&IID_ICoreWebView2Environment9,(void **)&env9))) {
        WebView2Callback *cb=webview2_callback_new(&g_contextMenuVtbl,&IID_ICoreWebView2ContextMenuRequestedEventHandler,env9,environment_retain,environment_release);
        if (cb) {
            g_context_menu_registered=SUCCEEDED(web11->lpVtbl->add_ContextMenuRequested(web11,(ICoreWebView2ContextMenuRequestedEventHandler *)cb,&g_context_menu_token));
            webview2_callback_release(cb);
        }
    }
    if (env9) env9->lpVtbl->Release(env9);
    if (environment) environment->lpVtbl->Release(environment);
    if (web2) web2->lpVtbl->Release(web2);
    if (web11) web11->lpVtbl->Release(web11);
}

/* ---- Callback implementations ---- */

static void release_composition(void)
{
    if (g_composition) {
        g_composition->lpVtbl->put_RootVisualTarget(g_composition,NULL);
        g_composition->lpVtbl->Release(g_composition);
        g_composition=NULL;
    }
    if (g_visual) { g_visual->lpVtbl->Release(g_visual);g_visual=NULL; }
    if (g_target) { g_target->lpVtbl->Release(g_target);g_target=NULL; }
    if (g_device) { g_device->lpVtbl->Release(g_device);g_device=NULL; }
}

static HRESULT create_window_controller(ICoreWebView2Environment *env)
{
    WebView2Callback *ch=webview2_callback_new(&g_ctrlVtbl,&IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,NULL,NULL,NULL);
    if (!ch) return E_OUTOFMEMORY;
    HRESULT hr=env->lpVtbl->CreateCoreWebView2Controller(env,g_parent_hwnd,(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *)ch);
    webview2_callback_release(ch);
    return hr;
}

WEBVIEW2_CALLBACK_METHODS(CompH,ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler)

static HRESULT STDMETHODCALLTYPE CompH_Invoke(
    ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *self,
    HRESULT hr,ICoreWebView2CompositionController *composition)
{
    ICoreWebView2Controller *controller=NULL;
    if (!g_parent_hwnd) return S_OK;
    if (SUCCEEDED(hr) && composition)
        hr=composition->lpVtbl->QueryInterface(composition,&IID_ICoreWebView2Controller,(void **)&controller);
    if (controller) {
        hr=asb_dcomp_create_root(g_parent_hwnd,&g_device,&g_target,&g_visual);
        if (SUCCEEDED(hr)) hr=composition->lpVtbl->put_RootVisualTarget(composition,g_visual);
        if (SUCCEEDED(hr)) hr=g_device->lpVtbl->Commit(g_device);
        if (SUCCEEDED(hr)) {
            g_composition=composition;
            composition->lpVtbl->AddRef(composition);
            CtrlH_Invoke(NULL,S_OK,controller);
            controller->lpVtbl->Release(controller);
            return S_OK;
        }
        controller->lpVtbl->Close(controller);
        controller->lpVtbl->Release(controller);
        release_composition();
    }
    ui_log(L"WebView2: Composition unavailable (0x%08X), using window controller",hr);
    return create_window_controller(((WebView2Callback *)self)->state);
}

static const ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandlerVtbl g_compVtbl={
    CompH_qi,CompH_addref,CompH_release,CompH_Invoke
};

static HRESULT STDMETHODCALLTYPE EnvH_Invoke(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This,
    HRESULT errorCode, ICoreWebView2Environment *env)
{
    ICoreWebView2Environment3 *env3=NULL;
    (void)This;
    if (!g_parent_hwnd) return S_OK;
    if (FAILED(errorCode) || !env) {
        ui_log(L"WebView2: Environment creation failed (0x%08X)", errorCode);
        return S_OK;
    }

    HRESULT hr=env->lpVtbl->QueryInterface(env,&IID_ICoreWebView2Environment3,(void **)&env3);
    if (SUCCEEDED(hr)) {
        WebView2Callback *ch=webview2_callback_new(&g_compVtbl,&IID_ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler,
                                                   env,environment_retain,environment_release);
        hr=ch?env3->lpVtbl->CreateCoreWebView2CompositionController(env3,g_parent_hwnd,
             (ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *)ch):E_OUTOFMEMORY;
        if (ch) webview2_callback_release(ch);
        env3->lpVtbl->Release(env3);
    }
    return FAILED(hr)?create_window_controller(env):S_OK;
}

static HRESULT STDMETHODCALLTYPE CtrlH_Invoke(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This,
    HRESULT errorCode, ICoreWebView2Controller *controller)
{
    ICoreWebView2 *webview = NULL;
    EventRegistrationToken token;
    wchar_t html_path[MAX_PATH];
    wchar_t url[MAX_PATH + 16];
    wchar_t exe_dir[MAX_PATH];
    wchar_t *slash;
    (void)This;

    if (!g_parent_hwnd) return S_OK;
    if (FAILED(errorCode) || !controller) {
        ui_log(L"WebView2: Controller creation failed (0x%08X)", errorCode);
        return S_OK;
    }

    g_controller = controller;
    controller->lpVtbl->AddRef(controller);

    if (FAILED(webview2_configure_controller(controller,TRUE,&webview))) {
        ui_log(L"WebView2: Failed to get CoreWebView2");
        return S_OK;
    }
    g_webview=webview;
    webview2_register_message(webview,&g_msgVtbl,NULL,NULL,NULL,&token);
    register_context_menu(webview);

    /* Resize to fill parent */
    webview2_resize(g_parent_hwnd);

    /* Navigate to local HTML */
    GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    slash = wcsrchr(exe_dir, L'\\');
    if (slash) *slash = L'\0';
    swprintf_s(html_path, MAX_PATH, L"%s\\web\\index.html", exe_dir);

    /* Check if file exists, fall back to source tree path for dev */
    if (GetFileAttributesW(html_path) == INVALID_FILE_ATTRIBUTES) {
        /* Try project directory (for development) */
        wchar_t proj_path[MAX_PATH];
        swprintf_s(proj_path, MAX_PATH, L"%s\\..\\web\\index.html", exe_dir);
        if (GetFileAttributesW(proj_path) != INVALID_FILE_ATTRIBUTES) {
            wcscpy_s(html_path, MAX_PATH, proj_path);
        }
    }

    swprintf_s(url, MAX_PATH + 16, L"file:///%s", html_path);
    /* Convert backslashes to forward slashes for file URL */
    {
        wchar_t *p;
        for (p = url + 8; *p; p++) {
            if (*p == L'\\') *p = L'/';
        }
    }

    webview->lpVtbl->Navigate(webview, url);
    return S_OK;
}

/* ---- Public API ---- */

static BOOL load_webview2_loader(void)
{
    wchar_t dll_path[MAX_PATH];
    wchar_t exe_dir[MAX_PATH];
    wchar_t *slash;

    GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    slash = wcsrchr(exe_dir, L'\\');
    if (slash) *slash = L'\0';

    /* Try next to exe first */
    swprintf_s(dll_path, MAX_PATH, L"%s\\WebView2Loader.dll", exe_dir);
    g_wv2_module = LoadLibraryW(dll_path);

    /* Try vendor directory (platform-specific) */
    if (!g_wv2_module) {
#ifdef _M_ARM64
        swprintf_s(dll_path, MAX_PATH, L"%s\\..\\vendor\\webview2\\arm64\\WebView2Loader.dll", exe_dir);
#else
        swprintf_s(dll_path, MAX_PATH, L"%s\\..\\vendor\\webview2\\x64\\WebView2Loader.dll", exe_dir);
#endif
        g_wv2_module = LoadLibraryW(dll_path);
    }

    if (!g_wv2_module) {
        ui_log(L"WebView2: Failed to load WebView2Loader.dll");
        return FALSE;
    }

    pfnCreateEnv = (PFN_CreateCoreWebView2EnvironmentWithOptions)
        GetProcAddress(g_wv2_module, "CreateCoreWebView2EnvironmentWithOptions");
    pfnGetVersion = (PFN_GetAvailableCoreWebView2BrowserVersionString)
        GetProcAddress(g_wv2_module, "GetAvailableCoreWebView2BrowserVersionString");

    if (!pfnCreateEnv) {
        ui_log(L"WebView2: Missing CreateCoreWebView2EnvironmentWithOptions");
        FreeLibrary(g_wv2_module);
        g_wv2_module = NULL;
        return FALSE;
    }

    return TRUE;
}

BOOL webview2_init(HWND parent, HINSTANCE hInstance)
{
    WebView2Callback *eh;
    wchar_t udf[MAX_PATH];
    wchar_t base[MAX_PATH];
    HRESULT hr;
    LPWSTR version = NULL;

    g_parent_hwnd = parent;
    g_hInstance = hInstance;
    g_ready = FALSE;
    g_queue_count = 0;

    if (!load_webview2_loader())
        return FALSE;

    /* Check runtime availability */
    if (pfnGetVersion) {
        hr = pfnGetVersion(NULL, &version);
        if (SUCCEEDED(hr) && version) {
            ui_log(L"WebView2 Runtime: %s", version);
            CoTaskMemFree(version);
        } else {
            ui_log(L"WebView2 Runtime not found. Please install Microsoft Edge WebView2 Runtime.");
            return FALSE;
        }
    }

    /* User data folder */
    if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH))
        wcscpy_s(base, MAX_PATH, L"C:\\ProgramData");
    swprintf_s(udf, MAX_PATH, L"%s\\AppSandbox\\WebView2Data", base);

    /* Create environment */
    eh=webview2_callback_new(&g_envVtbl,&IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,NULL,NULL,NULL);
    if (!eh) return FALSE;
    hr=pfnCreateEnv(NULL,udf,NULL,(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *)eh);
    webview2_callback_release(eh);
    if (FAILED(hr)) {
        ui_log(L"WebView2: CreateEnvironment failed (0x%08X)", hr);
        return FALSE;
    }

    return TRUE;
}

void webview2_post(const wchar_t *json)
{
    if (!json) return;

    if (g_ready && g_webview) {
        g_webview->lpVtbl->PostWebMessageAsJson(g_webview, json);
    } else {
        /* Queue for later */
        if (g_queue_count < MAX_QUEUED) {
            size_t len = wcslen(json) + 1;
            wchar_t *copy = (wchar_t *)malloc(len * sizeof(wchar_t));
            if (copy) {
                wcscpy_s(copy, len, json);
                g_queue[g_queue_count++] = copy;
            }
        }
    }
}

void webview2_mark_ready(void)
{
    int i;
    if (!g_webview || g_ready) return;
    g_ready = TRUE;
    for (i = 0; i < g_queue_count; i++) {
        g_webview->lpVtbl->PostWebMessageAsJson(g_webview, g_queue[i]);
        free(g_queue[i]);
    }
    g_queue_count = 0;
    ui_log(L"WebView2: Ready");
}

BOOL webview2_handle_input(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp)
{
    if (!g_composition || !g_controller || hwnd!=g_parent_hwnd) return FALSE;
    POINT point={(SHORT)LOWORD(lp),(SHORT)HIWORD(lp)};
    UINT32 data=0;
    switch (msg) {
    case WM_MOVE:
        g_controller->lpVtbl->NotifyParentWindowPositionChanged(g_controller);
        return FALSE;
    case WM_SHOWWINDOW:
        g_controller->lpVtbl->put_IsVisible(g_controller,wp && !IsIconic(hwnd));
        return FALSE;
    case WM_SETFOCUS:
        g_controller->lpVtbl->MoveFocus(g_controller,COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return FALSE;
    case WM_SETCURSOR: {
        HCURSOR cursor=NULL;
        if (LOWORD(lp)!=HTCLIENT || FAILED(g_composition->lpVtbl->get_Cursor(g_composition,&cursor))) return FALSE;
        SetCursor(cursor);
        return TRUE;
    }
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT track={sizeof(track),TME_LEAVE,hwnd,0};
        TrackMouseEvent(&track);
        break;
    }
    case WM_MOUSELEAVE:
        wp=0;
        break;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        ScreenToClient(hwnd,&point);
        data=(UINT32)(SHORT)HIWORD(wp);
        break;
    case WM_LBUTTONDOWN: case WM_MBUTTONDOWN: case WM_RBUTTONDOWN: case WM_XBUTTONDOWN:
    case WM_LBUTTONDBLCLK: case WM_MBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_XBUTTONDBLCLK:
        g_controller->lpVtbl->MoveFocus(g_controller,COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        SetCapture(hwnd);
        data=HIWORD(wp);
        break;
    case WM_LBUTTONUP: case WM_MBUTTONUP: case WM_RBUTTONUP: case WM_XBUTTONUP:
        if (GetCapture()==hwnd && !(wp&(MK_LBUTTON|MK_MBUTTON|MK_RBUTTON|MK_XBUTTON1|MK_XBUTTON2)))
            ReleaseCapture();
        data=HIWORD(wp);
        break;
    default:
        return FALSE;
    }
    g_composition->lpVtbl->SendMouseInput(g_composition,(COREWEBVIEW2_MOUSE_EVENT_KIND)msg,
        (COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS)LOWORD(wp),data,point);
    return TRUE;
}

void webview2_resize(HWND parent)
{
    if (g_composition && g_controller)
        g_controller->lpVtbl->put_IsVisible(g_controller,IsWindowVisible(parent) && !IsIconic(parent));
    webview2_resize_controller(g_controller,parent);
}

void webview2_cleanup(void)
{
    int i;
    if (g_context_menu_registered && g_webview) {
        ICoreWebView2_11 *web11=NULL;
        if (SUCCEEDED(g_webview->lpVtbl->QueryInterface(g_webview,&IID_ICoreWebView2_11,(void **)&web11))) {
            web11->lpVtbl->remove_ContextMenuRequested(web11,g_context_menu_token);
            web11->lpVtbl->Release(web11);
        }
    }
    g_context_menu_registered=FALSE;
    g_parent_hwnd=NULL;
    release_composition();
    if (g_controller) {
        g_controller->lpVtbl->Close(g_controller);
        g_controller->lpVtbl->Release(g_controller);
        g_controller = NULL;
    }
    if (g_webview) {
        g_webview->lpVtbl->Release(g_webview);
        g_webview = NULL;
    }
    for (i = 0; i < g_queue_count; i++)
        free(g_queue[i]);
    g_queue_count = 0;
    g_ready = FALSE;

    if (g_wv2_module) {
        FreeLibrary(g_wv2_module);
        g_wv2_module = NULL;
    }
}

BOOL webview2_is_ready(void)
{
    return g_ready;
}

/* ---- JSON builder ---- */

void jb_init(JsonBuilder *jb, wchar_t *buf, size_t cap)
{
    jb->buf = buf;
    jb->cap = cap;
    jb->len = 0;
    jb->count = 0;
    if (cap > 0) buf[0] = L'\0';
}

void jb_append(JsonBuilder *jb, const wchar_t *s)
{
    size_t slen = wcslen(s);
    if (jb->len + slen < jb->cap) {
        wcscpy_s(jb->buf + jb->len, jb->cap - jb->len, s);
        jb->len += slen;
    }
}

void jb_append_escaped(JsonBuilder *jb, const wchar_t *s)
{
    jb->len += api_json_escape_string(s, jb->buf + jb->len, jb->cap - jb->len);
}

void jb_object_begin(JsonBuilder *jb)
{
    jb_append(jb, L"{");
    jb->count = 0;
}

void jb_object_end(JsonBuilder *jb)
{
    jb_append(jb, L"}");
}

void jb_array_begin(JsonBuilder *jb, const wchar_t *key)
{
    if (jb->count > 0) jb_append(jb, L",");
    jb_append(jb, L"\"");
    jb_append(jb, key);
    jb_append(jb, L"\":[");
    jb->count = 0;
}

void jb_array_end(JsonBuilder *jb)
{
    jb_append(jb, L"]");
    jb->count = 1; /* so next field gets a comma */
}

void jb_string(JsonBuilder *jb, const wchar_t *key, const wchar_t *val)
{
    if (jb->count > 0) jb_append(jb, L",");
    jb_append(jb, L"\"");
    jb_append(jb, key);
    jb_append(jb, L"\":\"");
    jb_append_escaped(jb, val ? val : L"");
    jb_append(jb, L"\"");
    jb->count++;
}

void jb_int(JsonBuilder *jb, const wchar_t *key, int val)
{
    wchar_t tmp[32];
    if (jb->count > 0) jb_append(jb, L",");
    swprintf_s(tmp, 32, L"\"%s\":%d", key, val);
    jb_append(jb, tmp);
    jb->count++;
}

void jb_bool(JsonBuilder *jb, const wchar_t *key, BOOL val)
{
    if (jb->count > 0) jb_append(jb, L",");
    jb_append(jb, L"\"");
    jb_append(jb, key);
    jb_append(jb, val ? L"\":true" : L"\":false");
    jb->count++;
}

/* ---- Simple JSON parser ---- */

/* Skip quoted values so they cannot be mistaken for property names. */
static const wchar_t *json_find_value(const wchar_t *json, const wchar_t *key)
{
    const wchar_t *p = json;
    size_t key_len;
    if (!json || !key) return NULL;
    key_len = wcslen(key);
    while (*p) {
        const wchar_t *start, *end;
        if (*p != L'"') { p++; continue; }
        start = ++p;
        while (*p && *p != L'"') {
            if (*p == L'\\' && p[1]) p += 2;
            else p++;
        }
        if (!*p) return NULL;
        end = p++;
        while (*p == L' ' || *p == L'\t' || *p == L'\n' || *p == L'\r') p++;
        if (*p != L':' || (size_t)(end - start) != key_len ||
            wcsncmp(start, key, key_len) != 0) continue;
        p++;
        while (*p == L' ' || *p == L'\t' || *p == L'\n' || *p == L'\r') p++;
        return p;
    }
    return NULL;
}

BOOL json_has_key(const wchar_t *json, const wchar_t *key)
{
    return json_find_value(json, key) != NULL;
}

BOOL json_get_string(const wchar_t *json, const wchar_t *key,
                     wchar_t *out, size_t out_len)
{
    const wchar_t *p = json_find_value(json, key);
    size_t o = 0;

    if (!p || !out || !out_len || *p != L'"') return FALSE;
    p++;

    /* Copy the value into `out`, DECODING JSON string escapes. \uXXXX -- what
       json.dumps/ensure_ascii and many HTTP clients emit for non-ASCII -- and \" \\ are
       decoded rather than stored as literal text, so e.g. non-ASCII passwords on the
       headless path stay intact. A \uXXXX yields one UTF-16 code unit directly; an
       astral character arrives as two \u escapes (a surrogate pair) and both units are
       stored, which is already valid UTF-16. */
    while (*p && *p != L'"') {
        wchar_t ch;
        if (*p == L'\\' && *(p + 1)) {
            p++;
            switch (*p) {
                case L'"':  ch = L'"';  p++; break;
                case L'\\': ch = L'\\'; p++; break;
                case L'/':  ch = L'/';  p++; break;
                case L'b':  ch = L'\b'; p++; break;
                case L'f':  ch = L'\f'; p++; break;
                case L'n':  ch = L'\n'; p++; break;
                case L'r':  ch = L'\r'; p++; break;
                case L't':  ch = L'\t'; p++; break;
                case L'u': {
                    unsigned v = 0; int i;
                    p++;
                    for (i = 0; i < 4; i++) {
                        wchar_t h = *p;
                        if (h >= L'0' && h <= L'9') v = (v << 4) | (unsigned)(h - L'0');
                        else if (h >= L'a' && h <= L'f') v = (v << 4) | (unsigned)(h - L'a' + 10);
                        else if (h >= L'A' && h <= L'F') v = (v << 4) | (unsigned)(h - L'A' + 10);
                        else { out[0] = 0; return FALSE; }
                        p++;
                    }
                    ch = (wchar_t)v;
                    break;
                }
                default: out[0] = 0; return FALSE;
            }
        } else {
            ch = *p;
            p++;
            if (ch < 0x20) { out[0] = 0; return FALSE; }
        }
        /* Embedded NUL would silently turn a decoded path into its prefix. */
        if (ch == 0) { out[0] = 0; return FALSE; }
        if (o + 1 >= out_len) { out[o] = 0; return FALSE; }
        out[o++] = ch;
    }
    if (*p != L'"') { out[0] = 0; return FALSE; }
    out[o] = 0;
    return TRUE;
}

BOOL json_get_int(const wchar_t *json, const wchar_t *key, int *out)
{
    const wchar_t *p = json_find_value(json, key);
    if (!p || !out) return FALSE;

    /* Handle quoted numbers from JS */
    if (*p == L'"') p++;
    *out = _wtoi(p);
    return TRUE;
}

BOOL json_get_bool(const wchar_t *json, const wchar_t *key, BOOL *out)
{
    const wchar_t *p = json_find_value(json, key);
    if (!p || !out) return FALSE;
    *out = (*p == L't' || *p == L'T') ? TRUE : FALSE;
    return TRUE;
}
