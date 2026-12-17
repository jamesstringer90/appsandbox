#include "mcp_server.h"
#include "api_json.h"
#include "api_contract.h"
#include "api_operations.h"
#include "asb_vm_id.h"
#include "asb_template_id.h"
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <limits.h>
#include <time.h>
#ifndef _WIN32
#include <pthread.h>
#endif


typedef struct { ApiJson json;wchar_t *text;ApiJsonToken *tokens; } Document;
typedef struct {
    char id[ASB_MCP_SESSION_ID_CAPACITY];unsigned references,subscription,reading;int ready,deleted;
    uint64_t cursor;time_t touched;
} Session;
struct AsbMcp {
    unsigned port;char token[64],version[64];Document catalog;AsbMcpEvents events;
    Session sessions[ASB_MCP_SESSIONS_MAX];
#ifdef _WIN32
    SRWLOCK lock;
#else
    pthread_mutex_t lock;
#endif
};

static void lock(AsbMcp *s)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&s->lock);
#else
    pthread_mutex_lock(&s->lock);
#endif
}
static void unlock(AsbMcp *s)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s->lock);
#else
    pthread_mutex_unlock(&s->lock);
#endif
}
static uint32_t parse(Document *d,const char *json)
{
    d->text=api_json_wide(json);
    if (!d->text) return errno==ENOMEM?ASB_MEMORY:ASB_INVALID;
    d->tokens=calloc(ASB_API_JSON_TOKENS,sizeof(*d->tokens));
    if (!d->tokens) return ASB_MEMORY;
    return api_json_parse(&d->json,d->text,d->tokens,ASB_API_JSON_TOKENS)?ASB_OK:ASB_INVALID;
}
static void dispose(Document *d) { free(d->text);free(d->tokens);memset(d,0,sizeof(*d)); }
static char *slice(const Document *d,int token)
{
    if (token<0 || token>=d->json.count) return NULL;
    return api_json_narrow(d->text+d->tokens[token].start,(size_t)(d->tokens[token].end-d->tokens[token].start));
}
static int field(const Document *d,int object,const wchar_t *name) { return api_json_field(&d->json,object,name); }
static void error(AsbMcpResponse *r,const char *id,int code,const char *message)
{
    ApiJsonBuffer b={0};char number[32];snprintf(number,sizeof(number),"%d",code);
    api_json_text(&b,"{\"jsonrpc\":\"2.0\",\"id\":");api_json_text(&b,id?id:"null");
    api_json_text(&b,",\"error\":{\"code\":");api_json_text(&b,number);api_json_text(&b,",\"message\":");api_json_quote(&b,message);api_json_text(&b,"}}");
    r->json=api_json_finish(&b);
}
static char *ssh_text(const Document *d,const wchar_t *key)
{
    const char *alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *encoded=api_json_string_utf8(&d->json,field(d,0,key));ApiJsonBuffer decoded={0},plain={0};unsigned bits=0,value=0;
    if (!encoded) return NULL;
    for (const char *p=encoded;*p && *p!='=';++p) {
        const char *digit=strchr(alphabet,*p);
        if (!digit) { decoded.failed=1;break; }
        value=(value<<6)|(unsigned)(digit-alphabet);bits+=6;
        if (bits>=8) { bits-=8;char byte=(char)(value>>bits);api_json_append(&decoded,&byte,1); }
    }
    free(encoded);
    if (decoded.failed) { free(decoded.bytes);return NULL; }
    for (size_t i=0;i<decoded.length;) {
        unsigned c=(unsigned char)decoded.bytes[i],amount=1,minimum=0;
        if (!c) { api_json_text(&plain,"\\0");++i;continue; }
        if (c<0x80) {}
        else if ((c&0xe0)==0xc0) { c&=31;amount=2;minimum=0x80; }
        else if ((c&0xf0)==0xe0) { c&=15;amount=3;minimum=0x800; }
        else if ((c&0xf8)==0xf0) { c&=7;amount=4;minimum=0x10000; }
        else amount=0;
        int valid=amount && i+amount<=decoded.length;
        for (unsigned j=1;valid && j<amount;++j) {
            unsigned next=(unsigned char)decoded.bytes[i+j];
            if ((next&0xc0)!=0x80) valid=0;
            c=(c<<6)|(next&63);
        }
        if (!valid || c<minimum || c>0x10ffff || (c>=0xd800 && c<=0xdfff)) {
            api_json_text(&plain,"\xef\xbf\xbd");++i;
        } else { api_json_append(&plain,decoded.bytes+i,amount);i+=amount; }
    }
    free(decoded.bytes);return api_json_finish(&plain);
}
static char *tool_result(int status,const char *json)
{
    Document document={0};ApiJsonBuffer b={0};char *metadata=NULL,*image=NULL;
    if (!json || parse(&document,json)) { dispose(&document);return NULL; }
    int image_token=field(&document,0,L"image"),metadata_token=field(&document,0,L"metadata");
    if (status<400 && image_token>=0 && metadata_token>=0) {
        metadata=slice(&document,metadata_token);image=slice(&document,image_token);
        if (!metadata || !image) goto failed;
        api_json_text(&b,"{\"content\":[{\"type\":\"text\",\"text\":");api_json_quote(&b,metadata);
        api_json_text(&b,"},{\"type\":\"image\",");
        if (image[0]!='{' || strlen(image)<2) goto failed;
        api_json_append(&b,image+1,strlen(image)-1);api_json_text(&b,"],\"structuredContent\":");api_json_text(&b,metadata);api_json_text(&b,"}");
    } else if (status<400 && field(&document,0,L"stdoutBase64")>=0) {
        ApiJsonBuffer summary={0};int count=0;api_json_text(&summary,"{");
        for (int i=1;i<document.tokens[0].next;) {
            int value=document.tokens[i].next;char *key=api_json_string_utf8(&document.json,i),*part=slice(&document,value);
            if (!key || !part) summary.failed=1;
            else if (strcmp(key,"stdoutBase64") && strcmp(key,"stderrBase64")) {
                if (count++) api_json_text(&summary,",");api_json_quote(&summary,key);api_json_text(&summary,":");api_json_text(&summary,part);
            }
            free(key);free(part);i=document.tokens[value].next;
        }
        api_json_text(&summary,"}");metadata=api_json_finish(&summary);
        if (!metadata) goto failed;
        api_json_text(&b,"{\"content\":[{\"type\":\"text\",\"text\":");api_json_quote(&b,metadata);api_json_text(&b,"}");
        const wchar_t *keys[]={L"stdoutBase64",L"stderrBase64"};
        const char *labels[]={"stdout:\n","stderr:\n"};
        for (size_t i=0;i<sizeof(keys)/sizeof(*keys);++i) {
            char *output=ssh_text(&document,keys[i]);
            if (!output && field(&document,0,keys[i])>=0) goto failed;
            if (output && output[0]) {
                ApiJsonBuffer message={0};api_json_text(&message,labels[i]);api_json_text(&message,output);char *value=api_json_finish(&message);
                if (!value) b.failed=1;
                else { api_json_text(&b,",{\"type\":\"text\",\"text\":");api_json_quote(&b,value);api_json_text(&b,"}"); }
                free(value);
            }
            free(output);
        }
        api_json_text(&b,"],\"structuredContent\":");api_json_text(&b,json);api_json_text(&b,"}");
    } else {
        api_json_text(&b,"{\"isError\":");api_json_text(&b,status>=400?"true":"false");
        api_json_text(&b,",\"content\":[{\"type\":\"text\",\"text\":");api_json_quote(&b,json);
        api_json_text(&b,"}],\"structuredContent\":");
        if (document.tokens[0].type==API_JSON_OBJECT) api_json_text(&b,json);
        else { api_json_text(&b,"{\"result\":");api_json_text(&b,json);api_json_text(&b,"}"); }
        api_json_text(&b,"}");
    }
    free(metadata);free(image);dispose(&document);return api_json_finish(&b);
failed:
    free(metadata);free(image);dispose(&document);free(b.bytes);return NULL;
}
static char *tool_error(const char *message)
{
    char *json=asb_api_error_json("invalid_arg",message),*result=json?tool_result(400,json):NULL;
    free(json);return result;
}
static const char *instructions=
    "AppSandbox exposes one host MCP backed by the same API used for VM operations. "
    "Discover VMs with vm_list and templates with template_list. Use their explicit vm_id or template_id. "
    "Use windows11 for Windows 11, ubuntu2604lts for Ubuntu 26.04 LTS, and macos27 for macOS 27. No other Linux distribution or version is supported. Use osName and capabilities.guestOsNames for display labels. "
    "Set openDisplay to false for windowless starts. "
    "Before desktop input call input_request_control with your identity, model vendor, exact model identifier, "
    "and a purpose of at most 300 characters. Use unknown when vendor or model information is unavailable. "
    "Check agent_has_control before input. When the user takes control, stop input and await input_wait_for_control; "
    "do not retry input or force takeover. Return control resumes unfinished work. "
    "Call input_finish when finished, cancelled, or abandoned. If agent_cancelled is true, acknowledge with input_finish "
    "and stop; do not start again without a new user instruction. Starting new work needs no approval. "
    "Screenshots and SSH do not acquire input or activate the overlay. Close SSH sessions when finished. "
    "Viewer presence is informational. Subscribe to existing API events with events_subscribe, read with events_read, "
    "and call events_unsubscribe when finished. Events have no replay. Refresh status after dropped events or stream end. "
    "Use input_status for input ownership.";
static const char *event_tools=
    "{\"name\":\"events_subscribe\",\"description\":\"Subscribe to future events from the existing API status stream.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}},"
    "{\"name\":\"events_read\",\"description\":\"Read bounded status events; refresh API state after dropped events or stream end.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"timeoutMs\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":" ASB_STRING(ASB_MCP_EVENTS_MAX_MS) "},\"maxEvents\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":" ASB_STRING(ASB_MCP_EVENTS_MAX) "}},\"additionalProperties\":false}},"
    "{\"name\":\"events_unsubscribe\",\"description\":\"Stop this MCP session's event subscription.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}";

static char *tools(AsbMcp *server)
{
    ApiJsonBuffer b={0};int array=field(&server->catalog,0,L"operations"),count=0;
    api_json_text(&b,"{\"tools\":[");
    for (int i=array+1;i<server->catalog.tokens[array].next;i=server->catalog.tokens[i].next) {
        if (count++) api_json_text(&b,",");
        api_json_text(&b,"{");
        const wchar_t *names[]={L"name",L"description",L"inputSchema"};
        for (size_t j=0;j<sizeof(names)/sizeof(*names);++j) {
            int token=field(&server->catalog,i,names[j]);
            if (token<0) { b.failed=1;break; }
            const ApiJsonToken *value=&server->catalog.tokens[token];
            if (j) api_json_text(&b,",");
            api_json_text(&b,"\"");api_json_append_wide(&b,names[j],wcslen(names[j]));api_json_text(&b,"\":");
            api_json_append_wide(&b,server->catalog.text+value->start,(size_t)(value->end-value->start));
        }
        api_json_text(&b,"}");
    }
    if (count) api_json_text(&b,",");api_json_text(&b,event_tools);api_json_text(&b,"]}");return api_json_finish(&b);
}
static int protocol_supported(const char *version)
{
    return !strcmp(version,"2025-03-26") || !strcmp(version,"2025-06-18") || !strcmp(version,"2025-11-25");
}
AsbMcp *asb_mcp_create(unsigned port,const char *token,const char *version,const AsbMcpEvents *events)
{
    AsbMcp *s=calloc(1,sizeof(*s));
    if (!s || strlen(token)>=sizeof(s->token) || strlen(version)>=sizeof(s->version)) { free(s);return NULL; }
    s->port=port;memcpy(s->token,token,strlen(token)+1);memcpy(s->version,version,strlen(version)+1);
    if (events) s->events=*events;
#ifdef _WIN32
    InitializeSRWLock(&s->lock);
#else
    pthread_mutex_init(&s->lock,NULL);
#endif
    if (parse(&s->catalog,asb_api_operations_json())) { asb_mcp_destroy(s);return NULL; }
    return s;
}
const ApiJson *asb_mcp_catalog(const AsbMcp *s) { return &s->catalog.json; }
void asb_mcp_destroy(AsbMcp *s)
{
    if (!s) return;
    dispose(&s->catalog);
#ifndef _WIN32
    pthread_mutex_destroy(&s->lock);
#endif
    memset(s->token,0,sizeof(s->token));free(s);
}
int asb_mcp_origin_allowed(AsbMcp *s,const char *origin)
{
    char expected[80];
    if (!origin || !origin[0]) return 1;
    snprintf(expected,sizeof(expected),"http://127.0.0.1:%u",s->port);
    if (!strcmp(origin,expected)) return 1;
    snprintf(expected,sizeof(expected),"http://localhost:%u",s->port);
    return !strcmp(origin,expected);
}
static Session *session(AsbMcp *s,const char *id,int create)
{
    Session *result=NULL,*available=NULL;time_t now=time(NULL);
    lock(s);
    for (size_t i=0;i<sizeof(s->sessions)/sizeof(*s->sessions);++i) {
        Session *current=&s->sessions[i];
        if (!current->references && (current->deleted || !current->id[0] || now-current->touched>ASB_MCP_SESSION_IDLE_SECONDS)) {
            if (!available) available=current;
            continue;
        }
        if (!create && id && !strcmp(current->id,id) && !current->deleted) { result=current;break; }
    }
    if (create && available) {
        uint64_t first=asb_vm_id_new(),second=asb_vm_id_new();
        if (first && second) {
            memset(available,0,sizeof(*available));
            snprintf(available->id,sizeof(available->id),"%016llx%016llx",(unsigned long long)first,(unsigned long long)second);
            result=available;
        }
    }
    if (result) { ++result->references;result->touched=now; }
    unlock(s);return result;
}
#define MCP_EVENT_BYTES 8192
#define MCP_EVENTS_OVERHEAD 512
#define MCP_EVENTS_CAPACITY (ASB_MCP_EVENTS_MAX*MCP_EVENT_BYTES+MCP_EVENTS_OVERHEAD)

int asb_mcp_write_events(char *output,char *const *ring,uint64_t sequence,int stopped,uint64_t *cursor,unsigned limit)
{
    unsigned count=0,dropped=0;
    uint64_t next=*cursor;
    if (sequence-next>ASB_API_EVENT_RING_CAPACITY) {
        dropped=(unsigned)(sequence-next-ASB_API_EVENT_RING_CAPACITY);
        next=sequence-ASB_API_EVENT_RING_CAPACITY;
    }
    static const char prefix[]="{\"events\":[";
    size_t position=sizeof(prefix)-1;
    memcpy(output,prefix,position);
    while (next<sequence && count<limit) {
        const char *event=ring[next++%ASB_API_EVENT_RING_CAPACITY];
        if (!event) continue;
        size_t length=strlen(event);
        if (position+length+MCP_EVENTS_OVERHEAD>=MCP_EVENTS_CAPACITY) { --next;break; }
        if (count++) output[position++]=',';
        memcpy(output+position,event,length);position+=length;
    }
    int n=snprintf(output+position,MCP_EVENTS_CAPACITY-position,
        "],\"subscribed\":true,\"connected\":%s,\"streamEnded\":%s,\"streamError\":null,\"droppedEvents\":%u,\"pendingEvents\":%llu}",
        stopped?"false":"true",stopped?"true":"false",dropped,(unsigned long long)(sequence-next));
    if (n<0 || (size_t)n>=MCP_EVENTS_CAPACITY-position) return 0;
    *cursor=next;
    return 1;
}

static char *events(AsbMcp *s,Session *client,const wchar_t *name,const Document *request,int arguments)
{
    int timeout=ASB_MCP_EVENTS_DEFAULT_MS,limit=ASB_MCP_EVENTS_MAX;
    if (!s->events.event_cursor || !s->events.events) return tool_error("Status events are unavailable.");
    if (arguments>=0) for (int i=arguments+1;i<request->tokens[arguments].next;) {
        wchar_t key[ASB_API_KEY_CAPACITY];
        if (!api_json_string(&request->json,i,key,sizeof(key)/sizeof(*key)) || wcscmp(name,L"events_read") ||
            (wcscmp(key,L"timeoutMs") && wcscmp(key,L"maxEvents"))) return tool_error("Unexpected event arguments.");
        i=request->tokens[request->tokens[i].next].next;
    }
    if (!wcscmp(name,L"events_subscribe")) {
        uint64_t cursor=s->events.event_cursor(s->events.context);
        lock(s);
        if (!client->subscription) { client->cursor=cursor;client->subscription=1; }
        unlock(s);
        return tool_result(200,"{\"subscribed\":true,\"connected\":true,\"streamEnded\":false,\"streamError\":null,\"pendingEvents\":0,\"droppedEvents\":0}");
    }
    if (!wcscmp(name,L"events_unsubscribe")) {
        lock(s);client->subscription=0;unlock(s);
        return tool_result(200,"{\"subscribed\":false,\"connected\":false}");
    }
    if (arguments>=0) {
        int token=field(request,arguments,L"timeoutMs");
        if (token!=-1 && !api_json_int(&request->json,token,&timeout)) return tool_error("timeoutMs must be an integer.");
        token=field(request,arguments,L"maxEvents");
        if (token!=-1 && !api_json_int(&request->json,token,&limit)) return tool_error("maxEvents must be an integer.");
    }
    if (timeout<0 || timeout>ASB_MCP_EVENTS_MAX_MS || limit<1 || limit>ASB_MCP_EVENTS_MAX) return tool_error("Invalid event read limits.");
    lock(s);
    if (!client->subscription || client->reading) { unlock(s);return tool_error("Subscribe before reading; only one event read can be pending per session."); }
    client->reading=1;uint64_t cursor=client->cursor;unlock(s);
    char *json=malloc(MCP_EVENTS_CAPACITY);
    int ok=json && s->events.events(s->events.context,&cursor,(unsigned)timeout,(unsigned)limit,json);
    lock(s);client->cursor=cursor;client->reading=0;unlock(s);
    char *result=ok?tool_result(200,json):NULL;free(json);return result;
}
static char *call_tool(AsbMcp *s,Session *client,const Document *request,int params)
{
    int name_token=field(request,params,L"name"),arguments=field(request,params,L"arguments"),operation=-1;
    if (name_token<0 || request->tokens[name_token].type!=API_JSON_STRING ||
        (arguments!=-1 && (arguments<0 || request->tokens[arguments].type!=API_JSON_OBJECT)))
        return tool_error("A tool name and object arguments are required.");
    wchar_t name[ASB_API_OPERATION_CAPACITY];
    if (!api_json_string(&request->json,name_token,name,ASB_API_OPERATION_CAPACITY)) return tool_error("Unknown API operation.");
    if (!wcscmp(name,L"events_subscribe") || !wcscmp(name,L"events_read") || !wcscmp(name,L"events_unsubscribe"))
        return events(s,client,name,request,arguments);
    int array=field(&s->catalog,0,L"operations");
    for (int i=array+1;i<s->catalog.tokens[array].next;i=s->catalog.tokens[i].next) {
        wchar_t candidate[ASB_API_OPERATION_CAPACITY];
        if (!api_json_string(&s->catalog.json,field(&s->catalog,i,L"name"),candidate,ASB_API_OPERATION_CAPACITY)) return NULL;
        if (!wcscmp(name,candidate)) { operation=i;break; }
    }
    if (operation<0) return tool_error("Unknown API operation.");
    wchar_t pattern[ASB_API_PATH_CAPACITY];
    if (!api_json_string(&s->catalog.json,field(&s->catalog,operation,L"path"),pattern,ASB_API_PATH_CAPACITY)) return NULL;
    char *method=api_json_string_utf8(&s->catalog.json,field(&s->catalog,operation,L"method")),*result=NULL;
    if (!method) return NULL;
    ApiJsonBuffer path={0},body={0};int count=0,valid=1;
    for (const wchar_t *p=pattern;valid && *p;) {
        if (*p!='{') { api_json_append_wide(&path,p++,1);continue; }
        const wchar_t *end=wcschr(p,'}');
        if (!end || end-p>=ASB_API_KEY_CAPACITY) { valid=0;break; }
        wchar_t key[ASB_API_KEY_CAPACITY];size_t n=(size_t)(end-p-1);
        wmemcpy(key,p+1,n);key[n]=0;
        int token=field(request,arguments,key);
        if (token<0) { valid=0;break; }
        const size_t suffix=wcslen(L"_index");
        if (n>=suffix && !wcscmp(key+n-suffix,L"_index")) {
            int index;
            if (!api_json_int(&request->json,token,&index)) { valid=0;break; }
            char number[32];snprintf(number,sizeof(number),"%d",index);api_json_text(&path,number);
        } else {
            if (request->tokens[token].type!=API_JSON_STRING) { valid=0;break; }
            char *value=api_json_string_utf8(&request->json,token);
            if (!value) { path.failed=1;break; }
            if (!wcscmp(key,L"vm_id")) valid=asb_vm_id_parse(value)!=0;
            else if (!wcscmp(key,L"template_id")) valid=asb_template_id_parse(value)!=0;
            else if (!wcscmp(key,L"ssh_session_id")) valid=strlen(value)==sizeof("ssh-0000000000000000")-1 && !strncmp(value,"ssh-",4) && strspn(value+4,"0123456789abcdef")==16;
            else if (!wcscmp(key,L"transfer_id")) valid=strlen(value)==sizeof("ft-0000000000000000")-1 && !strncmp(value,"ft-",3) && strspn(value+3,"0123456789abcdef")==16 && strcmp(value+3,"0000000000000000");
            else valid=0;
            if (valid) api_json_text(&path,value);
            free(value);
        }
        p=end+1;
    }
    int schema=field(&s->catalog,operation,L"inputSchema"),properties=field(&s->catalog,schema,L"properties");
    api_json_text(&body,"{");
    if (arguments>=0) for (int i=arguments+1;valid && i<request->tokens[arguments].next;) {
        int value=request->tokens[i].next;wchar_t key[ASB_API_KEY_CAPACITY];
        if (!api_json_string(&request->json,i,key,ASB_API_KEY_CAPACITY) || field(&s->catalog,properties,key)<0) { valid=0;break; }
        if (!asb_api_path_property(pattern,key)) {
            if (!strcmp(method,"GET")) { valid=0;break; }
            if (count++) api_json_text(&body,",");
            api_json_text(&body,"\"");api_json_append_wide(&body,key,wcslen(key));api_json_text(&body,"\":");
            const ApiJsonToken *item=&request->tokens[value];
            api_json_append_wide(&body,request->text+item->start,(size_t)(item->end-item->start));
        }
        i=request->tokens[value].next;
    }
    api_json_text(&body,"}");char *route=api_json_finish(&path),*payload=api_json_finish(&body);
    if (!route || !payload) { free(method);free(route);free(payload);return NULL; }
    if (valid) {
        int timeout=ASB_MCP_DEFAULT_MS,token=field(request,arguments,L"timeoutMs"),requested;
        if (token>=0 && api_json_int(&request->json,token,&requested))
            timeout=requested<0 || requested>ASB_MCP_DEFAULT_MS?ASB_MCP_DEFAULT_MS+ASB_MCP_GRACE_MS:requested+ASB_MCP_GRACE_MS;
        char *json=NULL;int status=asb_mcp_api_request(s->port,s->token,method,route,payload,(unsigned)timeout,&json);
        if (json) result=tool_result(status,json);free(json);
    } else result=tool_error("Invalid, missing, or unexpected tool arguments. Use explicit VM and template IDs.");
    free(method);free(route);free(payload);return result;
}
void asb_mcp_request(AsbMcp *s,const char *verb,const char *session_id,const char *protocol,const char *body,AsbMcpResponse *response)
{
    Document request={0};Session *client=NULL;char *id=NULL,*method=NULL,*result=NULL;
    memset(response,0,sizeof(*response));response->status=200;
    uint32_t validation=ASB_OK;
    if (!strcmp(verb,"POST")) {
        validation=body?parse(&request,body):ASB_INVALID;
        if (!validation) validation=asb_api_document_error(&request.json);
        response->invalid_body=validation==ASB_INVALID;
    }
    if (protocol && protocol[0] && !protocol_supported(protocol)) { response->status=400;error(response,NULL,-32600,"Unsupported MCP protocol version.");goto done; }
    if (!strcmp(verb,"GET")) { response->status=405;return; }
    if (!strcmp(verb,"DELETE")) {
        client=session(s,session_id,0);
        if (!client) { response->status=session_id && session_id[0]?404:400;return; }
        lock(s);client->deleted=1;client->subscription=0;--client->references;unlock(s);return;
    }
    if (strcmp(verb,"POST")) { response->status=405;return; }
    if (validation==ASB_MEMORY) {
        response->status=500;error(response,NULL,-32603,"MCP could not complete the request.");goto done;
    }
    if (validation) {
        response->status=400;error(response,NULL,-32700,"Invalid JSON-RPC request.");goto done;
    }
    int id_token=field(&request,0,L"id");
    if (id_token>=0) {
        if (request.tokens[id_token].type!=API_JSON_NUMBER && request.tokens[id_token].type!=API_JSON_STRING) { error(response,NULL,-32600,"Invalid request ID.");goto done; }
        id=slice(&request,id_token);
        if (!id) goto internal;
    }
    int rpc=field(&request,0,L"jsonrpc"),method_token=field(&request,0,L"method");
    wchar_t version[sizeof(L"2.0")/sizeof(wchar_t)];
    if (!api_json_string(&request.json,rpc,version,sizeof(version)/sizeof(*version)) || wcscmp(version,L"2.0") ||
        method_token<0 || request.tokens[method_token].type!=API_JSON_STRING) {
        error(response,id,-32600,"Expected JSON-RPC 2.0 and a method.");goto done;
    }
    method=api_json_string_utf8(&request.json,method_token);
    if (!method) goto internal;
    int params=field(&request,0,L"params");
    if (params!=-1 && (params<0 || request.tokens[params].type!=API_JSON_OBJECT)) { error(response,id,-32602,"params must be an object.");goto done; }
    if (!strcmp(method,"initialize")) {
        if (!id || (session_id && session_id[0])) { response->status=400;error(response,id,-32600,"Initialize requires an ID and no existing session.");goto done; }
        int requested_token=field(&request,params,L"protocolVersion");
        char *requested=NULL;
        if (requested_token>=0 && request.tokens[requested_token].type==API_JSON_STRING) {
            requested=api_json_string_utf8(&request.json,requested_token);
            if (!requested) goto internal;
        }
        const char *selected=requested && protocol_supported(requested)?requested:"2025-11-25";
        ApiJsonBuffer b={0};api_json_text(&b,"{\"protocolVersion\":");api_json_quote(&b,selected);
        api_json_text(&b,",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"appsandbox\",\"version\":");api_json_quote(&b,s->version);
        api_json_text(&b,"},\"instructions\":");api_json_quote(&b,instructions);api_json_text(&b,"}");result=api_json_finish(&b);free(requested);
    } else {
        client=session(s,session_id,0);
        if (!client) { response->status=session_id && session_id[0]?404:400;error(response,id,-32600,"An initialized MCP session is required.");goto done; }
        if (!id) {
            if (!strcmp(method,"notifications/initialized")) { lock(s);client->ready=1;unlock(s); }
            response->status=202;goto done;
        }
        lock(s);int ready=client->ready;unlock(s);
        if (!strcmp(method,"ping")) { ApiJsonBuffer b={0};api_json_text(&b,"{}");result=api_json_finish(&b); }
        else if (!ready) error(response,id,-32600,"Send notifications/initialized before using tools.");
        else if (!strcmp(method,"tools/list")) result=tools(s);
        else if (!strcmp(method,"tools/call")) result=call_tool(s,client,&request,params);
        else error(response,id,-32601,"Method not found.");
    }
    if (result) {
        ApiJsonBuffer b={0};api_json_text(&b,"{\"jsonrpc\":\"2.0\",\"id\":");api_json_text(&b,id);api_json_text(&b,",\"result\":");api_json_text(&b,result);api_json_text(&b,"}");response->json=api_json_finish(&b);
    }
    if (response->json && !strcmp(method,"initialize")) {
        client=session(s,NULL,1);
        if (!client) {
            free(response->json);response->status=503;error(response,id,-32603,"The MCP session limit was reached.");goto done;
        }
        memcpy(response->session,client->id,sizeof(response->session));
    }
internal:
    if (!response->json) error(response,id,-32603,"MCP could not complete the request.");
done:
    if (!response->json && response->status==200) response->status=500;
    if (client) { lock(s);--client->references;unlock(s); }
    free(id);free(method);free(result);dispose(&request);
}
