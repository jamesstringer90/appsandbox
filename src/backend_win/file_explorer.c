#include "file_explorer.h"
#include "webview2_bridge.h"
#include "resource.h"
#include <dwmapi.h>
#include <shlwapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WM_FILE_RESPONSE (WM_APP+1)
#define FILE_WINDOW_CLASS L"AppSandboxFileExplorer"
#define FILE_WINDOW_PROPERTY L"AppSandboxFileExplorer"

typedef struct Reply { struct Reply *next;wchar_t *json; } Reply;
typedef struct {
    volatile LONG refs;
    SRWLOCK lock;
    HWND window,owner;
    AsbFilesTarget target;
    ICoreWebView2Controller *controller;
    ICoreWebView2 *web;
    EventRegistrationToken message_token;
    BOOL registered;
    unsigned pending;
    Reply *head,*tail;
    wchar_t url[MAX_PATH*3];
} Explorer;
typedef struct { Explorer *state;int id;wchar_t operation[64];wchar_t body[1]; } Request;

static void retain(void *state) { Explorer *s=state;InterlockedIncrement(&s->refs); }
static void release(void *state) { Explorer *s=state;if (!InterlockedDecrement(&s->refs)) free(s); }

static void post(Explorer *s,const wchar_t *json)
{
    if (s->window && s->web) s->web->lpVtbl->PostWebMessageAsJson(s->web,json);
}
static wchar_t *response(int id,uint32_t error,const char *body)
{
    int count=body?MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,body,-1,NULL,0):0;
    if (body && !count) error=ASB_FILES_DATA;
    size_t capacity=(size_t)count+512;
    wchar_t *json=calloc(capacity,sizeof(*json)),*value=count?calloc((size_t)count,sizeof(*value)):NULL;
    if (!json) { free(value);return NULL; }
    if (count && (!value || !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,body,-1,value,count))) error=ASB_FILES_DATA;
    swprintf_s(json,capacity,L"{\"type\":\"result\",\"requestId\":%d,\"error\":\"%hs\",\"result\":%ls}",id,asb_file_error(error),error||!value?L"{}":value);
    free(value);return json;
}
static DWORD WINAPI worker(LPVOID context)
{
    Request *request=context;Explorer *s=request->state;char *body=NULL;
    uint32_t error=asb_file_execute_json(&s->target,request->operation,request->body,0,&body);
    wchar_t *json=response(request->id,error,body);asb_file_free(body);
    Reply *reply=json?calloc(1,sizeof(*reply)):NULL;
    AcquireSRWLockExclusive(&s->lock);
    --s->pending;
    if (reply && s->window) {
        reply->json=json;
        if (s->tail) s->tail->next=reply;else s->head=reply;
        s->tail=reply;PostMessageW(s->window,WM_FILE_RESPONSE,0,0);
    } else { free(json);free(reply); }
    ReleaseSRWLockExclusive(&s->lock);
    free(request);release(s);return 0;
}

WEBVIEW2_CALLBACK_METHODS(message,ICoreWebView2WebMessageReceivedEventHandler)
static HRESULT STDMETHODCALLTYPE message_invoke(ICoreWebView2WebMessageReceivedEventHandler *self,ICoreWebView2 *sender,ICoreWebView2WebMessageReceivedEventArgs *args)
{
    (void)sender;Explorer *s=((WebView2Callback *)self)->state;LPWSTR source=NULL,json=NULL;
    if (!s->window || FAILED(args->lpVtbl->get_Source(args,&source)) || !source || _wcsicmp(source,s->url)) { CoTaskMemFree(source);return S_OK; }
    CoTaskMemFree(source);
    if (FAILED(args->lpVtbl->get_WebMessageAsJson(args,&json)) || !json) return S_OK;
    wchar_t op[64];int id;
    if (!json_get_string(json,L"action",op,ARRAYSIZE(op))) goto done;
    if (!wcscmp(op,L"uiReady")) { post(s,L"{\"type\":\"ready\"}");goto done; }
    if (!wcscmp(op,L"close")) { PostMessageW(s->window,WM_CLOSE,0,0);goto done; }
    if (!json_get_int(json,L"requestId",&id) || id<1) goto done;
    if (wcslen(json)>(!wcscmp(op,L"file_transfer_batch")?1048576u:65535u)) {
        wchar_t *reply=response(id,ASB_FILES_INVALID,NULL);if (reply) post(s,reply);free(reply);goto done;
    }
    if (wcscmp(op,L"file_list") && wcscmp(op,L"file_transfer_start") && wcscmp(op,L"file_transfer_batch") && wcscmp(op,L"file_transfer_list") &&
        wcscmp(op,L"file_transfer_status") && wcscmp(op,L"file_transfer_cancel") && wcscmp(op,L"file_transfer_clear")) goto done;
    AcquireSRWLockExclusive(&s->lock);
    BOOL busy=s->pending>=8;
    if (!busy) ++s->pending;
    ReleaseSRWLockExclusive(&s->lock);
    if (busy) { wchar_t *reply=response(id,ASB_FILES_BUSY,NULL);if (reply) post(s,reply);free(reply);goto done; }
    Request *request=calloc(1,sizeof(*request)+(wcslen(json)+1)*sizeof(wchar_t));
    HANDLE thread=NULL;
    if (request) {
        request->state=s;request->id=id;wcscpy_s(request->operation,ARRAYSIZE(request->operation),op);
        memcpy(request->body,json,(wcslen(json)+1)*sizeof(wchar_t));retain(s);
        thread=CreateThread(NULL,0,worker,request,0,NULL);
        if (thread) CloseHandle(thread);else { release(s);free(request); }
    }
    if (!thread) {
        AcquireSRWLockExclusive(&s->lock);--s->pending;ReleaseSRWLockExclusive(&s->lock);
        wchar_t *reply=response(id,ASB_FILES_MEMORY,NULL);if (reply) post(s,reply);free(reply);
    }
done:
    CoTaskMemFree(json);return S_OK;
}
static ICoreWebView2WebMessageReceivedEventHandlerVtbl message_vtable={message_qi,message_addref,message_release,message_invoke};

WEBVIEW2_CALLBACK_METHODS(controller,ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
static HRESULT STDMETHODCALLTYPE controller_invoke(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self,HRESULT hr,ICoreWebView2Controller *controller)
{
    Explorer *s=((WebView2Callback *)self)->state;
    if (!s->window) { if (controller) controller->lpVtbl->Close(controller);return S_OK; }
    if (FAILED(hr) || !controller) { MessageBoxW(s->window,L"Could not open the file explorer.",L"App Sandbox",MB_OK|MB_ICONERROR);DestroyWindow(s->window);return S_OK; }
    s->controller=controller;controller->lpVtbl->AddRef(controller);
    hr=controller->lpVtbl->get_CoreWebView2(controller,&s->web);
    if (SUCCEEDED(hr) && s->web) {
        ICoreWebView2Settings *settings=NULL;
        if (SUCCEEDED(s->web->lpVtbl->get_Settings(s->web,&settings)) && settings) {
            settings->lpVtbl->put_AreDevToolsEnabled(settings,FALSE);settings->lpVtbl->put_IsStatusBarEnabled(settings,FALSE);
            settings->lpVtbl->put_AreDefaultContextMenusEnabled(settings,FALSE);settings->lpVtbl->Release(settings);
        }
        WebView2Callback *messages=webview2_callback_new(&message_vtable,&IID_ICoreWebView2WebMessageReceivedEventHandler,s,retain,release);
        if (messages) {
            hr=s->web->lpVtbl->add_WebMessageReceived(s->web,(ICoreWebView2WebMessageReceivedEventHandler *)messages,&s->message_token);
            webview2_callback_release(messages);s->registered=SUCCEEDED(hr);
        } else hr=E_OUTOFMEMORY;
        RECT bounds;GetClientRect(s->window,&bounds);controller->lpVtbl->put_Bounds(controller,bounds);
        if (SUCCEEDED(hr)) hr=s->web->lpVtbl->Navigate(s->web,s->url);
    } else hr=E_FAIL;
    if (FAILED(hr)) { MessageBoxW(s->window,L"Could not initialize the file explorer.",L"App Sandbox",MB_OK|MB_ICONERROR);DestroyWindow(s->window); }
    return S_OK;
}
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl controller_vtable={controller_qi,controller_addref,controller_release,controller_invoke};

static LRESULT CALLBACK window_proc(HWND window,UINT message,WPARAM wp,LPARAM lp)
{
    Explorer *s=(Explorer *)GetWindowLongPtrW(window,GWLP_USERDATA);
    if (message==WM_NCCREATE) {
        s=((CREATESTRUCTW *)lp)->lpCreateParams;retain(s);s->window=window;SetWindowLongPtrW(window,GWLP_USERDATA,(LONG_PTR)s);return TRUE;
    }
    if (!s) return DefWindowProcW(window,message,wp,lp);
    switch (message) {
    case WM_SIZE:
        if (s->controller) { RECT bounds;GetClientRect(window,&bounds);s->controller->lpVtbl->put_Bounds(s->controller,bounds); }return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *size=(MINMAXINFO *)lp;UINT dpi=GetDpiForWindow(window);size->ptMinTrackSize.x=MulDiv(580,dpi,96);size->ptMinTrackSize.y=MulDiv(380,dpi,96);
        RECT parent;
        if (GetWindowRect(s->owner,&parent)) {
            size->ptMinTrackSize.x=min(size->ptMinTrackSize.x,MulDiv(parent.right-parent.left,9,10));
            size->ptMinTrackSize.y=min(size->ptMinTrackSize.y,MulDiv(parent.bottom-parent.top,9,10));
        }
        return 0;
    }
    case WM_FILE_RESPONSE: {
        AcquireSRWLockExclusive(&s->lock);Reply *head=s->head;s->head=s->tail=NULL;ReleaseSRWLockExclusive(&s->lock);
        while (head) { Reply *next=head->next;post(s,head->json);free(head->json);free(head);head=next; }return 0;
    }
    case WM_DESTROY: {
        RemovePropW(s->owner,FILE_WINDOW_PROPERTY);
        AcquireSRWLockExclusive(&s->lock);s->window=NULL;Reply *head=s->head;s->head=s->tail=NULL;ReleaseSRWLockExclusive(&s->lock);
        while (head) { Reply *next=head->next;free(head->json);free(head);head=next; }
        if (s->web && s->registered) s->web->lpVtbl->remove_WebMessageReceived(s->web,s->message_token);
        if (s->controller) s->controller->lpVtbl->Close(s->controller);
        if (s->web) s->web->lpVtbl->Release(s->web);
        if (s->controller) s->controller->lpVtbl->Release(s->controller);
        s->web=NULL;s->controller=NULL;return 0;
    }
    case WM_NCDESTROY:
        SetWindowLongPtrW(window,GWLP_USERDATA,0);release(s);break;
    }
    return DefWindowProcW(window,message,wp,lp);
}

BOOL asb_file_explorer_show(HWND owner,ICoreWebView2Environment *environment,const AsbFilesTarget *target)
{
    HWND existing=GetPropW(owner,FILE_WINDOW_PROPERTY);
    if (existing && IsWindow(existing)) { ShowWindow(existing,SW_RESTORE);SetForegroundWindow(existing);return TRUE; }
    if (!environment || !target || !target->id) return FALSE;
    Explorer *s=calloc(1,sizeof(*s));if (!s) return FALSE;
    s->refs=1;InitializeSRWLock(&s->lock);s->owner=owner;s->target=*target;
    wchar_t path[MAX_PATH];DWORD len=GetModuleFileNameW(NULL,path,ARRAYSIZE(path));wchar_t *slash=wcsrchr(path,L'\\');
    DWORD url_length=ARRAYSIZE(s->url);
    if (!len || len>=ARRAYSIZE(path) || !slash || wcscpy_s(slash+1,ARRAYSIZE(path)-(slash+1-path),L"web\\file-explorer.html") ||
        GetFileAttributesW(path)==INVALID_FILE_ATTRIBUTES || FAILED(UrlCreateFromPathW(path,s->url,&url_length,0))) { free(s);return FALSE; }
    HINSTANCE instance=GetModuleHandleW(NULL);WNDCLASSEXW cls={0};cls.cbSize=sizeof(cls);cls.lpfnWndProc=window_proc;cls.hInstance=instance;cls.lpszClassName=FILE_WINDOW_CLASS;
    cls.hCursor=LoadCursorW(NULL,IDC_ARROW);cls.hbrBackground=(HBRUSH)(COLOR_WINDOW+1);
    cls.hIcon=cls.hIconSm=LoadIconW(instance,MAKEINTRESOURCEW(IDI_APPSANDBOX));
    if (!RegisterClassExW(&cls) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) { free(s);return FALSE; }
    RECT parent;if (!GetWindowRect(owner,&parent)) { release(s);return FALSE; }
    int width=MulDiv(parent.right-parent.left,9,10),height=MulDiv(parent.bottom-parent.top,9,10);
    MONITORINFO monitor={sizeof(monitor)};
    BOOL has_work_area=GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST),&monitor);
    if (has_work_area) {
        width=min(width,monitor.rcWork.right-monitor.rcWork.left);
        height=min(height,monitor.rcWork.bottom-monitor.rcWork.top);
    }
    int x=parent.left+(parent.right-parent.left-width)/2,y=parent.top+(parent.bottom-parent.top-height)/2;
    if (has_work_area) {
        x=max(monitor.rcWork.left,min(x,monitor.rcWork.right-width));
        y=max(monitor.rcWork.top,min(y,monitor.rcWork.bottom-height));
    }
    HWND window=CreateWindowExW(0,FILE_WINDOW_CLASS,L"File transfer",WS_OVERLAPPEDWINDOW,x,y,width,height,owner,NULL,instance,s);
    if (!window) { release(s);return FALSE; }
    SetPropW(owner,FILE_WINDOW_PROPERTY,window);
    BOOL dark=TRUE;DwmSetWindowAttribute(window,20,&dark,sizeof(dark));
    WebView2Callback *cb=webview2_callback_new(&controller_vtable,&IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,s,retain,release);
    HRESULT hr=cb?environment->lpVtbl->CreateCoreWebView2Controller(environment,window,(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *)cb):E_OUTOFMEMORY;
    if (cb) webview2_callback_release(cb);
    if (FAILED(hr)) DestroyWindow(window);else { ShowWindow(window,SW_SHOW);SetForegroundWindow(window); }
    release(s);return SUCCEEDED(hr);
}
