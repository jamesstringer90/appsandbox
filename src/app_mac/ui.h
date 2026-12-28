#import <Foundation/Foundation.h>
#import <WebKit/WebKit.h>

void ui_set_webview(WKWebView *webView);
void ui_post_message(NSDictionary *message);
void ui_handle_message(NSString *json);
BOOL ui_confirm_shutdown(uint64_t vm_id, BOOL force, BOOL viewer);

int ui_open_display(uint64_t vm_id);
void ui_shutdown(void);
