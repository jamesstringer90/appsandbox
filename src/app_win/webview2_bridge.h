#ifndef WEBVIEW2_BRIDGE_H
#define WEBVIEW2_BRIDGE_H

#include <windows.h>
#include "WebView2.h"

typedef struct {
    const void *lpVtbl;
    LONG refs;
    const IID *iid;
    void *state;
    void (*release)(void *);
} WebView2Callback;
WebView2Callback *webview2_callback_new(const void *,const IID *,void *,void (*)(void *),void (*)(void *));
HRESULT webview2_callback_query(WebView2Callback *,REFIID,void **);
ULONG webview2_callback_addref(WebView2Callback *);
ULONG webview2_callback_release(WebView2Callback *);

HRESULT webview2_configure_controller(ICoreWebView2Controller *,BOOL,ICoreWebView2 **);
HRESULT webview2_register_message(ICoreWebView2 *,const void *,void *,void (*)(void *),void (*)(void *),EventRegistrationToken *);
void webview2_resize_controller(ICoreWebView2Controller *,HWND);

#define WEBVIEW2_CALLBACK_METHODS(prefix,type) \
static HRESULT STDMETHODCALLTYPE prefix##_qi(type *self,REFIID iid,void **out) { return webview2_callback_query((WebView2Callback*)self,iid,out); } \
static ULONG STDMETHODCALLTYPE prefix##_addref(type *self) { return webview2_callback_addref((WebView2Callback*)self); } \
static ULONG STDMETHODCALLTYPE prefix##_release(type *self) { return webview2_callback_release((WebView2Callback*)self); }


/* Initialize WebView2 in the given parent window.
   Returns TRUE if initialization started (async completion). */
BOOL webview2_init(HWND parent, HINSTANCE hInstance);

/* Post a JSON message to the WebView2 frontend.
   Safe to call before WebView2 is ready (messages are queued). */
void webview2_post(const wchar_t *json);

/* Flush queued messages. Call when JS signals it is ready. */
void webview2_flush_queue(void);

/* Resize the WebView2 to fill the parent's client area. */
void webview2_resize(HWND parent);

/* Synchronize the controller with the native window's visibility. */
void webview2_sync_visibility(HWND parent);

/* Clean up WebView2 resources. */
void webview2_cleanup(void);

/* Check if WebView2 is ready to receive messages. */
BOOL webview2_is_ready(void);

/* Set callback for incoming messages from the JS frontend. */
typedef void (*WebView2MessageCallback)(const wchar_t *json);
void webview2_set_message_callback(WebView2MessageCallback cb);

/* ---- JSON builder helpers ---- */

typedef struct {
    wchar_t *buf;
    size_t   cap;
    size_t   len;
    int      count;  /* number of key-value pairs at current level */
} JsonBuilder;

void jb_init(JsonBuilder *jb, wchar_t *buf, size_t cap);
void jb_object_begin(JsonBuilder *jb);
void jb_object_end(JsonBuilder *jb);
void jb_array_begin(JsonBuilder *jb, const wchar_t *key);
void jb_array_end(JsonBuilder *jb);
void jb_string(JsonBuilder *jb, const wchar_t *key, const wchar_t *val);
void jb_int(JsonBuilder *jb, const wchar_t *key, int val);
void jb_bool(JsonBuilder *jb, const wchar_t *key, BOOL val);

/* Low-level append helpers (for building raw JSON arrays, etc.) */
void jb_append(JsonBuilder *jb, const wchar_t *s);
void jb_append_escaped(JsonBuilder *jb, const wchar_t *s);

/* ---- Simple JSON parser (for messages from JS) ---- */

BOOL json_has_key(const wchar_t *json, const wchar_t *key);

/* Extract a string value for a given key from a JSON string.
   Returns TRUE if found. out is null-terminated. */
BOOL json_get_string(const wchar_t *json, const wchar_t *key,
                     wchar_t *out, size_t out_len);

/* Extract an integer value for a given key. Returns TRUE if found. */
BOOL json_get_int(const wchar_t *json, const wchar_t *key, int *out);

/* Extract a boolean value for a given key. Returns TRUE if found. */
BOOL json_get_bool(const wchar_t *json, const wchar_t *key, BOOL *out);

#endif /* WEBVIEW2_BRIDGE_H */
