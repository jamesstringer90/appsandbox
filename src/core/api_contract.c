#include "api_contract.h"
#include "asb_template_id.h"
#include <stdarg.h>
#include "asb_events.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>

void asb_api_log_endpoints(unsigned port)
{
    const char *names[]={"API","MCP"},*paths[]={"/v1","/mcp"};
    for (unsigned i=0;i<2;++i) {
        char message[128];
        snprintf(message,sizeof(message),"%s: http://127.0.0.1:%u%s",names[i],port,paths[i]);
        CoreVmEvent event={0};
        event.type=CORE_VM_EVENT_LOG;event.str_value=message;
        asb_events_emit(&event);
    }
}

int asb_api_integer(const ApiJson *json,int object,const wchar_t *key,int *value,int fallback,int required)
{
    int token=api_json_field(json,object,key);
    if (token==-1 && !required) { *value=fallback;return 1; }
    return api_json_int(json,token,value);
}

static int optional_boolean(const ApiJson *json,int object,const wchar_t *key,int *value,int fallback)
{
    int token=api_json_field(json,object,key);
    if (token==-1) { *value=fallback;return 1; }
    return api_json_bool(json,token,value);
}

static uint32_t parse_input(const ApiJson *json,AsbApiInputBatch *batch)
{
    int array=api_json_field(json,0,L"actions"),total=0;
    if (array<0 || json->tokens[array].type!=API_JSON_ARRAY) return ASB_INVALID;
    for (int token=array+1;token<json->tokens[array].next;token=json->tokens[token].next) {
        if (batch->count>=ASB_INPUT_ACTIONS_MAX || json->tokens[token].type!=API_JSON_OBJECT) return ASB_INVALID;
        AsbApiInputAction *a=&batch->actions[batch->count++];wchar_t type[32];
        if (!api_json_string(json,api_json_field(json,token,L"type"),type,sizeof(type)/sizeof(*type))) return ASB_INVALID;
        if (!wcscmp(type,L"move") || !wcscmp(type,L"click")) {
            a->type=!wcscmp(type,L"move")?INPUT_MOUSE_MOVE:ASB_API_CLICK;
            if (!asb_api_integer(json,token,L"x",&a->x,0,1) || !asb_api_integer(json,token,L"y",&a->y,0,1) ||
                !asb_api_integer(json,token,L"width",&a->width,0,1) || !asb_api_integer(json,token,L"height",&a->height,0,1) ||
                !asb_api_integer(json,token,L"button",&a->button,0,0) || a->width<ASB_INPUT_DIMENSION_MIN || (unsigned)a->width>DISPLAY_MAX_WIDTH ||
                a->height<ASB_INPUT_DIMENSION_MIN || (unsigned)a->height>DISPLAY_MAX_HEIGHT || a->x<0 || a->x>=a->width || a->y<0 || a->y>=a->height || a->button<INPUT_BTN_LEFT || a->button>INPUT_BTN_MIDDLE) return ASB_INVALID;
        } else if (!wcscmp(type,L"text") || !wcscmp(type,L"unicode")) {
            a->type=!wcscmp(type,L"unicode")?INPUT_UNICODE:ASB_API_TEXT;
            size_t capacity=2*ASB_INPUT_TEXT_MAX+1;
            a->text=calloc(capacity,sizeof(*a->text));if (!a->text) return ASB_MEMORY;
            if (!api_json_string(json,api_json_field(json,token,L"text"),a->text,capacity)) return ASB_INVALID;
            int length=0;
            for (const wchar_t *p=a->text;*p;++p,++length) {
                if (*p>=0xd800 && *p<=0xdbff) { ++p;if (*p<0xdc00 || *p>0xdfff) return ASB_INVALID; }
                else if (*p>=0xdc00 && *p<=0xdfff) return ASB_INVALID;
            }
            if (length>ASB_INPUT_TEXT_MAX || (total+=length)>ASB_INPUT_TEXT_MAX) return ASB_INVALID;
        } else if (!wcscmp(type,L"key")) {
            a->type=INPUT_KEY_PHYSICAL;
            if (!asb_api_integer(json,token,L"scan",&a->scan,0,1) || a->scan<1 || a->scan>UINT8_MAX ||
                !optional_boolean(json,token,L"down",&a->down,1) || !optional_boolean(json,token,L"extended",&a->extended,0)) return ASB_INVALID;
        } else if (!wcscmp(type,L"button")) {
            a->type=INPUT_MOUSE_BUTTON;
            if (!asb_api_integer(json,token,L"button",&a->button,0,0) || a->button<INPUT_BTN_LEFT || a->button>INPUT_BTN_MIDDLE ||
                !optional_boolean(json,token,L"down",&a->down,1)) return ASB_INVALID;
        } else if (!wcscmp(type,L"gamepad")) {
            int slot,connected,lx,ly,rx,ry,lt,rt;
            if (!asb_api_integer(json,token,L"slot",&slot,0,0) || slot<0 || (unsigned)slot>=INPUT_PAD_SLOTS ||
                !optional_boolean(json,token,L"connected",&connected,1) ||
                !asb_api_integer(json,token,L"lx",&lx,0,0) || lx<ASB_INPUT_PAD_AXIS_MIN || lx>ASB_INPUT_PAD_AXIS_MAX ||
                !asb_api_integer(json,token,L"ly",&ly,0,0) || ly<ASB_INPUT_PAD_AXIS_MIN || ly>ASB_INPUT_PAD_AXIS_MAX ||
                !asb_api_integer(json,token,L"rx",&rx,0,0) || rx<ASB_INPUT_PAD_AXIS_MIN || rx>ASB_INPUT_PAD_AXIS_MAX ||
                !asb_api_integer(json,token,L"ry",&ry,0,0) || ry<ASB_INPUT_PAD_AXIS_MIN || ry>ASB_INPUT_PAD_AXIS_MAX ||
                !asb_api_integer(json,token,L"lt",&lt,0,0) || lt<0 || lt>ASB_INPUT_PAD_TRIGGER_MAX ||
                !asb_api_integer(json,token,L"rt",&rt,0,0) || rt<0 || rt>ASB_INPUT_PAD_TRIGGER_MAX) return ASB_INVALID;
            uint32_t mask=0;
            int buttons=api_json_field(json,token,L"buttons");
            if (buttons!=-1) {
                if (buttons<0 || json->tokens[buttons].type!=API_JSON_ARRAY) return ASB_INVALID;
                static const wchar_t *const names[]={L"menu",L"view",L"a",L"b",L"x",L"y",L"up",L"down",
                    L"left",L"right",L"lb",L"rb",L"ls",L"rs",L"guide",L"share"};
                for (int j=buttons+1;j<json->tokens[buttons].next;j=json->tokens[j].next) {
                    wchar_t name[16];unsigned bit=0;
                    if (!api_json_string(json,j,name,sizeof(name)/sizeof(*name))) return ASB_INVALID;
                    while (bit<sizeof(names)/sizeof(*names) && wcscmp(name,names[bit])) ++bit;
                    if (bit==sizeof(names)/sizeof(*names) || (mask&(1u<<bit))) return ASB_INVALID;
                    mask|=1u<<bit;
                }
            }
            if (!connected && (mask || lx || ly || rx || ry || lt || rt)) return ASB_INVALID;
            batch->devices|=ASB_BATCH_GAMEPAD(slot);
            a->type=INPUT_PAD_STATE;
            a->pad=input_pad_state(slot,mask,lt,rt,lx,ly,rx,ry);
            if (!connected) a->pad=(InputPacket){INPUT_MAGIC,INPUT_PAD_REMOVE,(uint32_t)slot,0,0};
        } else if (!wcscmp(type,L"scroll")) {
            a->type=INPUT_MOUSE_WHEEL;
            if (!asb_api_integer(json,token,L"delta",&a->delta,0,1) || a->delta < -ASB_INPUT_SCROLL_MAX || a->delta>ASB_INPUT_SCROLL_MAX) return ASB_INVALID;
        } else return ASB_INVALID;
        if (a->type!=INPUT_PAD_STATE) batch->devices|=ASB_BATCH_DESKTOP;
    }
    return batch->count?ASB_OK:ASB_INVALID;
}

static void input_fields(ApiJsonBuffer *b,const char *format,...)
{
    char fields[512];
    va_list args;
    va_start(args,format);
    int n=vsnprintf(fields,sizeof(fields),format,args);
    va_end(args);
    if (n<0 || (size_t)n>=sizeof(fields)) b->failed=1;
    else api_json_append(b,fields,(size_t)n);
}

char *asb_api_input_json(const AsbApiInputStatus *s,int handled,int native)
{
    enum { LEFT_TRIGGER=1,RIGHT_TRIGGER,LOW_MOTOR,HIGH_MOTOR,DURATION,DURATION_UNIT_MS=10 };
    ApiJsonBuffer b={0};
    char id[ASB_VM_ID_TEXT_SIZE];asb_vm_id_format(s->id,id);
    if (handled) input_fields(&b,"{\"handledActions\":%d,\"acknowledgement\":\"%s\",\"control\":",
        handled,native?"virtual_device_dispatched":"injector_processed");
    input_fields(&b,"{\"vmId\":\"%s\",\"vm\":",id);api_json_quote(&b,s->name);
    const AsbGamepadStatus *pads=s->gamepads;
    input_fields(&b,",\"state\":\"%s\",\"generation\":%lld,\"work_id\":%lld,"
        "\"agent_has_control\":%s,\"agent_waiting_for_control\":%s,\"user_has_control\":%s,"
        "\"agent_finished\":%s,\"agent_cancelled\":%s,\"revoked\":%s,"
        "\"gamepadVersion\":%u,\"gamepadError\":%u,\"gamepads\":[",
        s->flags&ASB_STATUS_AGENT_HAS_CONTROL?"agent":s->flags&ASB_STATUS_USER_PAUSED?"user":"available",
        (long long)s->generation,(long long)s->work_id,
        s->flags&ASB_STATUS_AGENT_HAS_CONTROL?"true":"false",s->flags&ASB_STATUS_AGENT_WAITING?"true":"false",
        s->flags&ASB_STATUS_USER_HAS_CONTROL?"true":"false",s->flags&ASB_STATUS_AGENT_FINISHED?"true":"false",
        s->flags&ASB_STATUS_AGENT_CANCELLED?"true":"false",s->flags&ASB_STATUS_USER_PAUSED?"true":"false",
        pads->version,asb_gamepad_error(pads));
    for (unsigned i=0;i<INPUT_PAD_SLOTS;++i) {
        const uint8_t *m=(const uint8_t *)pads->motors[i];
        input_fields(&b,"%s{\"slot\":%u,\"attached\":%s,\"active\":%s,\"motorSequence\":%u,"
            "\"low\":%u,\"high\":%u,\"leftTrigger\":%u,\"rightTrigger\":%u,\"durationMs\":%u}",
            i?",":"",i,pads->attached&(1u<<i)?"true":"false",pads->active&(1u<<i)?"true":"false",
            pads->motor_sequence[i],m[LOW_MOTOR],m[HIGH_MOTOR],m[LEFT_TRIGGER],m[RIGHT_TRIGGER],m[DURATION]*DURATION_UNIT_MS);
    }
    input_fields(&b,"],\"viewer_open\":%s,\"viewer_focused\":%s",s->open?"true":"false",s->focused?"true":"false");
    if (!(s->flags&ASB_STATUS_AGENT_FINISHED)) {
        api_json_text(&b,",\"identity\":");api_json_quote(&b,s->identity);
        api_json_text(&b,",\"vendor\":");api_json_quote(&b,s->vendor);
        api_json_text(&b,",\"model\":");api_json_quote(&b,s->model);
        api_json_text(&b,",\"purpose\":");api_json_quote(&b,s->purpose);
    }
    api_json_text(&b,",\"cursor\":");
    if (s->x==UINT32_MAX || s->y==UINT32_MAX) api_json_text(&b,"null");
    else input_fields(&b,"{\"xNormalized\":%u,\"yNormalized\":%u,\"range\":%u}",s->x,s->y,INPUT_MOUSE_ABSOLUTE_MAX);
    api_json_text(&b,handled?"}}":"}");return api_json_finish(&b);
}

void asb_api_free_input(AsbApiInputBatch *batch)
{
    if (!batch) return;
    for (int i=0;i<batch->count;++i) free(batch->actions[i].text);
    free(batch);
}

static uint32_t input_send(void *context,const AsbApiInputOps *ops,uint32_t type,uint32_t a,uint32_t b,uint32_t c)
{
    InputPacket packet={INPUT_MAGIC,type,a,b,c};return ops->send(context,&packet);
}

uint32_t asb_api_perform_input(const AsbApiInputBatch *batch,void *context,const AsbApiInputOps *ops)
{
    const AsbApiInputAction *actions=batch->actions;
    int count=batch->count;
    uint32_t error=0;
    for (int i=0;i<count && !error;++i) {
        const AsbApiInputAction *a=&actions[i];
        if (a->type==INPUT_MOUSE_MOVE || a->type==ASB_API_CLICK) {
            uint32_t x=(uint32_t)(((uint64_t)a->x*INPUT_MOUSE_ABSOLUTE_MAX+(a->width-1)/2)/(a->width-1));
            uint32_t y=(uint32_t)(((uint64_t)a->y*INPUT_MOUSE_ABSOLUTE_MAX+(a->height-1)/2)/(a->height-1));
            error=input_send(context,ops,INPUT_MOUSE_MOVE,x,y,INPUT_MOUSE_NORMALIZED);
            if (!error && a->type==ASB_API_CLICK) {
                error=input_send(context,ops,INPUT_MOUSE_BUTTON,(uint32_t)a->button,1,0);ops->sleep(ASB_INPUT_CLICK_MS);
                if (!error) error=input_send(context,ops,INPUT_MOUSE_BUTTON,(uint32_t)a->button,0,0);
            }
        } else if (a->type==ASB_API_TEXT || a->type==INPUT_UNICODE) {
            unsigned sent=0;
            for (const wchar_t *p=a->text;*p && !error;++p) {
                uint32_t scalar=(uint32_t)*p;
                if (a->type==INPUT_UNICODE) {
                    if (scalar>=0xd800 && scalar<=0xdbff) scalar=0x10000+((scalar-0xd800)<<10)+((uint32_t)*++p-0xdc00);
                    error=input_send(context,ops,INPUT_UNICODE,scalar,0,0);
                } else {
                    if (scalar=='\r' && p[1]=='\n') { scalar='\n';++p; }
                    error=ops->text(context,scalar);
                }
                ops->sleep(ASB_INPUT_CHARACTER_MS);
                if (!error && !(++sent%ASB_INPUT_BARRIER_CHARS)) error=ops->barrier(context,0);
            }
        } else if (a->type==INPUT_PAD_STATE) error=ops->send(context,&a->pad);
        else if (a->type==INPUT_KEY_PHYSICAL)
            error=input_send(context,ops,a->type,0,(uint32_t)a->scan,(a->extended?INPUT_KEY_EXTENDED:0)|(a->down?0:INPUT_KEY_UP));
        else if (a->type==INPUT_MOUSE_BUTTON) error=input_send(context,ops,a->type,(uint32_t)a->button,(uint32_t)a->down,0);
        else error=input_send(context,ops,a->type,(uint32_t)a->delta,0,0);
        if (!error && (a->type!=INPUT_PAD_STATE || i+1==count || actions[i+1].type!=INPUT_PAD_STATE))
            error=ops->barrier(context,a->type==INPUT_PAD_STATE);
    }
    return error;
}

char *asb_api_error_json(const char *code,const char *message)
{
    if (!code || !message) return NULL;
    ApiJsonBuffer b={0};
    api_json_text(&b,"{\"error\":{\"code\":");api_json_quote(&b,code);
    api_json_text(&b,",\"message\":");api_json_quote(&b,message);
    api_json_text(&b,"}}");return api_json_finish(&b);
}

AsbApiOperationError asb_api_operation_error(uint32_t error,int input_operation)
{
    switch (error) {
    case ASB_MEMORY:return (AsbApiOperationError){500,"memory","Allocation failed."};
    case ASB_INVALID:case ASB_DATA:return (AsbApiOperationError){400,"invalid_arg","Invalid operation arguments or guest response."};
    case ASB_DENIED:return input_operation?
        (AsbApiOperationError){409,"user_has_control","The user has control. Stop input and wait for Return control; do not retry input automatically."}:
        (AsbApiOperationError){403,"permission_denied","The guest has not granted access to the requested feature."};
    case ASB_CANCELLED:return (AsbApiOperationError){410,"agent_cancelled","The user stopped this work. Finish it and do not start it again without a new user instruction."};
    case ASB_TIMEOUT:case ASB_WAIT_TIMEOUT:return (AsbApiOperationError){504,"timeout","The operation timed out waiting for the guest."};
    case ASB_SSH_SESSION_LIMIT:return (AsbApiOperationError){409,"ssh_session_limit_reached","All host SSH sessions are in use. Read completed sessions through exit or close an unused session with ssh_close."};
    case ASB_NOT_READY:case ASB_BUSY:return (AsbApiOperationError){409,"not_ready","The VM input channel or requested operation is not ready."};
    case ASB_NOT_FOUND:return (AsbApiOperationError){404,"not_found","The requested session was not found for this VM."};
    case ASB_NOT_SUPPORTED:return (AsbApiOperationError){501,"not_supported","This text cannot be represented with the host keyboard layout. Use physical key actions."};
    case ASB_CALL_NOT_IMPLEMENTED:return (AsbApiOperationError){501,"not_supported","The requested feature is not supported for this guest platform."};
    default:return (AsbApiOperationError){500,"automation_failed","The host could not complete the operation."};
    }
}

int asb_api_path_property(const wchar_t *pattern,const wchar_t *key)
{
    wchar_t placeholder[ASB_API_KEY_CAPACITY+2];
    size_t length=wcslen(key);
    if (!pattern || length>=ASB_API_KEY_CAPACITY) return 0;
    placeholder[0]='{';wmemcpy(placeholder+1,key,length);placeholder[length+1]='}';placeholder[length+2]=0;
    return wcsstr(pattern,placeholder)!=NULL;
}

static int match_path(const wchar_t *pattern,const wchar_t *path)
{
    while (*pattern && *path) {
        if (*pattern!='{') { if (*pattern++!=*path++) return 0;continue; }
        const wchar_t *end=wcschr(pattern,'}');
        if (!end || *path=='/') return 0;
        while (*path && *path!='/') ++path;
        pattern=end+1;
    }
    return !*pattern && !*path;
}

static int schema_valid(const ApiJson *catalog,int schema,const ApiJson *request,int value,const wchar_t *pattern,uint32_t *error)
{
    if (schema<0 || value<0) return 0;
    wchar_t type[16]={0};
    api_json_string(catalog,api_json_field(catalog,schema,L"type"),type,sizeof(type)/sizeof(*type));
    int actual=request->tokens[value].type,number=0,minimum,maximum;
    if (!wcscmp(type,L"integer")) {
        if (!api_json_int(request,value,&number)) return 0;
        if (api_json_int(catalog,api_json_field(catalog,schema,L"minimum"),&minimum) && number<minimum) return 0;
        if (api_json_int(catalog,api_json_field(catalog,schema,L"maximum"),&maximum) && number>maximum) return 0;
    } else if (!wcscmp(type,L"boolean")) {
        if (!api_json_bool(request,value,&number)) return 0;
    } else if (!wcscmp(type,L"string") && actual!=API_JSON_STRING) return 0;
    else if (!wcscmp(type,L"object") && actual!=API_JSON_OBJECT) return 0;
    else if (!wcscmp(type,L"array") && actual!=API_JSON_ARRAY) return 0;
    int enumeration=api_json_field(catalog,schema,L"enum");
    if (actual==API_JSON_STRING) {
        size_t capacity=(size_t)(request->tokens[value].end-request->tokens[value].start)+1;
        wchar_t *text=calloc(capacity,sizeof(*text));
        if (!text) { *error=ASB_MEMORY;return 0; }
        if (!api_json_string(request,value,text,capacity)) { free(text);return 0; }
        int length=0;
        for (size_t i=0;text[i];++i,++length) if (text[i]>=0xd800 && text[i]<=0xdbff) ++i;
        int valid=(!api_json_int(catalog,api_json_field(catalog,schema,L"minLength"),&minimum) || length>=minimum) &&
            (!api_json_int(catalog,api_json_field(catalog,schema,L"maxLength"),&maximum) || length<=maximum);
        if (enumeration>=0) {
            int found=0;wchar_t candidate[128];
            for (int i=enumeration+1;i<catalog->tokens[enumeration].next;i=catalog->tokens[i].next)
                if (api_json_string(catalog,i,candidate,sizeof(candidate)/sizeof(*candidate)) && !wcscmp(text,candidate)) { found=1;break; }
            valid=valid && found;
        }
        free(text);if (!valid) return 0;
    } else if (enumeration>=0) return 0;
    if (actual==API_JSON_OBJECT) {
        int properties=api_json_field(catalog,schema,L"properties");
        for (int key=value+1;key<request->tokens[value].next;) {
            wchar_t name[ASB_API_KEY_CAPACITY];
            if (!api_json_string(request,key,name,ASB_API_KEY_CAPACITY) || asb_api_path_property(pattern,name)) return 0;
            int property=api_json_field(catalog,properties,name),item=request->tokens[key].next;
            if (property<0 || !schema_valid(catalog,property,request,item,NULL,error)) return 0;
            key=request->tokens[item].next;
        }
        int required=api_json_field(catalog,schema,L"required");
        if (required>=0) for (int i=required+1;i<catalog->tokens[required].next;i=catalog->tokens[i].next) {
            wchar_t name[ASB_API_KEY_CAPACITY];
            if (!api_json_string(catalog,i,name,ASB_API_KEY_CAPACITY)) return 0;
            if (!asb_api_path_property(pattern,name) && api_json_field(request,value,name)<0) return 0;
        }
    } else if (actual==API_JSON_ARRAY) {
        int count=0,items=api_json_field(catalog,schema,L"items");
        for (int i=value+1;i<request->tokens[value].next;i=request->tokens[i].next) {
            if (items<0 || !schema_valid(catalog,items,request,i,NULL,error)) return 0;
            ++count;
        }
        if (api_json_int(catalog,api_json_field(catalog,schema,L"minItems"),&minimum) && count<minimum) return 0;
        if (api_json_int(catalog,api_json_field(catalog,schema,L"maxItems"),&maximum) && count>maximum) return 0;
    }
    return 1;
}

static uint32_t validate_operation(const ApiJson *catalog,const char *method,const char *path,const ApiJson *request,AsbApiInputBatch **input)
{
    if (strncmp(path,"/v1/",4)) return ASB_OK;
    size_t length=strcspn(path+4,"?"),prefix=0;
    wchar_t route[2048];
    const char *tail=path+4;
    if (!strncmp(tail,"vms/",4)) { wmemcpy(route,L"/vm-ids/",8);prefix=8;tail+=4;length-=4; }
    else if (!strncmp(tail,"templates/",10)) { wmemcpy(route,L"/template-ids/",14);prefix=14;tail+=10;length-=10; }
    else { route[0]='/';prefix=1; }
    if (length>=sizeof(route)/sizeof(*route)-prefix) return ASB_INVALID;
    for (size_t i=0;i<length;++i) route[prefix+i]=(unsigned char)tail[i];
    route[prefix+length]=0;
    const ApiJsonToken *tokens=catalog->tokens;
    uint32_t error=ASB_OK;
    int valid=1;
    wchar_t expected[16];size_t n=strlen(method);
    if (n>=sizeof(expected)/sizeof(*expected)) return ASB_INVALID;
    for (size_t j=0;j<=n;++j) expected[j]=(unsigned char)method[j];
    int array=api_json_field(catalog,0,L"operations");
    for (int i=array+1;i<tokens[array].next;i=tokens[i].next) {
        wchar_t pattern[ASB_API_PATH_CAPACITY],verb[sizeof(expected)/sizeof(*expected)];
        if (!api_json_string(catalog,api_json_field(catalog,i,L"path"),pattern,ASB_API_PATH_CAPACITY) ||
            !api_json_string(catalog,api_json_field(catalog,i,L"method"),verb,sizeof(verb)/sizeof(*verb))) { valid=0;break; }
        if (wcscmp(verb,expected) || !match_path(pattern,route)) continue;
        valid=schema_valid(catalog,api_json_field(catalog,i,L"inputSchema"),request,0,pattern,&error);
        wchar_t operation[ASB_API_OPERATION_CAPACITY];
        if (valid && api_json_string(catalog,api_json_field(catalog,i,L"name"),operation,ASB_API_OPERATION_CAPACITY) && !wcscmp(operation,L"input")) {
            if (!input) return ASB_INVALID;
            AsbApiInputBatch *batch=calloc(1,sizeof(*batch));
            if (!batch) return ASB_MEMORY;
            error=parse_input(request,batch);
            if (error) asb_api_free_input(batch);
            else *input=batch;
        }
        break;
    }
    return error?error:valid?ASB_OK:ASB_INVALID;
}

typedef struct { const wchar_t *name;int type;size_t capacity; } Field;

static const Field fields[]={
    {L"ramMb",API_JSON_NUMBER,0},{L"hddGb",API_JSON_NUMBER,0},
    {L"cpuCores",API_JSON_NUMBER,0},{L"gpuMode",API_JSON_NUMBER,0},
    {L"gpuMemoryMb",API_JSON_NUMBER,0},
    {L"networkMode",API_JSON_NUMBER,0},{L"snapIndex",API_JSON_NUMBER,0},
    {L"branchIndex",API_JSON_NUMBER,0},{L"timeoutMs",API_JSON_NUMBER,0},
    {L"sshEnabled",API_JSON_TRUE,0},{L"sshDeployKey",API_JSON_TRUE,0},
    {L"testMode",API_JSON_TRUE,0},{L"isTemplate",API_JSON_TRUE,0},
    {L"openDisplay",API_JSON_TRUE,0},{L"force",API_JSON_TRUE,0},
    {L"closeStdin",API_JSON_TRUE,0},{L"pty",API_JSON_TRUE,0},
    {L"automaticallyDisableExtraDisplays",API_JSON_TRUE,0},
    {L"fullscreen",API_JSON_TRUE,0},
    {L"hdrEnabled",API_JSON_TRUE,0},
    {L"name",API_JSON_STRING,ASB_API_NAME_CAPACITY},{L"osType",API_JSON_STRING,CORE_VM_OS_TYPE_MAX},
    {L"imagePath",API_JSON_STRING,ASB_API_HOST_PATH_CAPACITY},{L"diskDirectory",API_JSON_STRING,ASB_API_HOST_PATH_CAPACITY},
    {L"templateName",API_JSON_STRING,ASB_API_NAME_CAPACITY},{L"templateId",API_JSON_STRING,ASB_TEMPLATE_ID_TEXT_SIZE},
    {L"adminUser",API_JSON_STRING,ASB_API_USER_CAPACITY},{L"adminPass",API_JSON_STRING,ASB_API_PASSWORD_CAPACITY},
    {L"gpuId",API_JSON_STRING,ASB_API_GPU_ID_CAPACITY},{L"netAdapter",API_JSON_STRING,ASB_API_ADAPTER_CAPACITY},
    {L"branchName",API_JSON_STRING,ASB_API_SNAPSHOT_NAME_CAPACITY}
};

uint32_t asb_api_document_error(const ApiJson *json)
{
    const ApiJsonToken *tokens=json->tokens;
    int valid=tokens[0].type==API_JSON_OBJECT;
    wchar_t *decoded=NULL;
    if (valid) {
        size_t length=wcslen(json->text);
        decoded=calloc(length+1,sizeof(*decoded));
        if (!decoded) return ASB_MEMORY;
        for (int i=0;valid && i<json->count;++i) {
            if (tokens[i].type!=API_JSON_STRING) continue;
            if (!api_json_string(json,i,decoded,length+1)) { valid=0;break; }
            for (size_t p=0;decoded[p];++p) {
                unsigned unit=(unsigned)decoded[p];
                if (unit>=0xd800 && unit<=0xdbff) {
                    unsigned low=(unsigned)decoded[++p];
                    if (low<0xdc00 || low>0xdfff) { valid=0;break; }
                } else if (unit>=0xdc00 && unit<=0xdfff) { valid=0;break; }
            }
        }
        for (int object=0;valid && object<json->count;++object) {
            if (tokens[object].type!=API_JSON_OBJECT) continue;
            for (int key=object+1;valid && key<tokens[object].next;) {
                if (!api_json_string(json,key,decoded,length+1) ||
                    api_json_field(json,object,decoded)<0) { valid=0;break; }
                key=tokens[tokens[key].next].next;
            }
        }
    }
    for (size_t i=0;valid && i<sizeof(fields)/sizeof(*fields);++i) {
        int token=api_json_field(json,0,fields[i].name),number;
        if (token==-1) continue;
        if (token<0) { valid=0;break; }
        if (fields[i].type==API_JSON_NUMBER) valid=api_json_int(json,token,&number);
        else if (fields[i].type==API_JSON_TRUE) valid=api_json_bool(json,token,&number);
        else valid=api_json_string(json,token,decoded,fields[i].capacity);
    }
    free(decoded);return valid?ASB_OK:ASB_INVALID;
}

uint32_t asb_api_parse_request(const ApiJson *catalog,const char *method,const char *path,const wchar_t *body,ApiJson *out,AsbApiInputBatch **input)
{
    if (input) *input=NULL;
    if (!method || !path) return ASB_INVALID;
    ApiJson json;
    ApiJsonToken *tokens=calloc(ASB_API_JSON_TOKENS,sizeof(*tokens));
    if (!tokens) return ASB_MEMORY;
    uint32_t error=api_json_parse(&json,body && *body?body:L"{}",tokens,ASB_API_JSON_TOKENS)?
        asb_api_document_error(&json):ASB_INVALID;
    if (!error) error=validate_operation(catalog,method,path,&json,input);
    if (!error && out) *out=json;
    else free(tokens);
    return error;
}

int asb_api_read_start(const ApiJson *json,int *snapshot,int *branch,wchar_t name[ASB_API_SNAPSHOT_NAME_CAPACITY],int *open_display)
{
    int token=api_json_field(json,0,L"branchName");
    name[0]=0;
    if (!asb_api_integer(json,0,L"snapIndex",snapshot,-1,0) ||
        !asb_api_integer(json,0,L"branchIndex",branch,-1,0) ||
        (token!=-1 && !api_json_string(json,token,name,ASB_API_SNAPSHOT_NAME_CAPACITY)) ||
        !optional_boolean(json,0,L"openDisplay",open_display,-1)) return 0;
    if (*snapshot < -2 || *branch < -1) return 0;
    if ((*branch>=0 || name[0]) && *snapshot==-1) return 0;
    if (*branch>=0 && name[0]) return 0;
    return 1;
}

static uint64_t route_session_id(const wchar_t *digits)
{
    uint64_t id=0;
    for (int i=0;i<16;++i) {
        unsigned c=(unsigned)digits[i];
        if (c>='0' && c<='9') c-='0';
        else if (c>='a' && c<='f') c-='a'-10;
        else return 0;
        id=(id<<4)|c;
    }
    return id;
}

const wchar_t *asb_api_headless_route(const char *method,const wchar_t *path,uint64_t *session_id)
{
    int get=!strcmp(method,"GET"),post=!strcmp(method,"POST"),del=!strcmp(method,"DELETE");
    *session_id=0;
    if (post && !wcscmp(path,L"screenshot")) return L"screenshot";
    if (!wcscmp(path,L"input")) return get?L"input_status":post?L"input":NULL;
    if (!wcscmp(path,L"input/control")) return post?L"request_control":del?L"finish":NULL;
    if (post && !wcscmp(path,L"input/wait")) return L"wait_control";
    if (post && !wcscmp(path,L"ssh/sessions")) return L"ssh_open";
    if (post && !wcscmp(path,L"files/list")) return L"file_list";
    if (!wcscmp(path,L"files/transfers")) return post?L"file_transfer_start":get?L"file_transfer_list":NULL;
    if (post && !wcscmp(path,L"files/transfers/batch")) return L"file_transfer_batch";
    if (!wcsncmp(path,L"files/transfers/ft-",19) && wcslen(path)==35) {
        uint64_t id=route_session_id(path+19);
        if (!id || (!get && !del)) return NULL;
        *session_id=id;return get?L"file_transfer_status":L"file_transfer_cancel";
    }
    if (!wcsncmp(path,L"ssh/sessions/ssh-",17) && wcslen(path)>=33) {
        uint64_t id=route_session_id(path+17);
        if (!id) return NULL;
        const wchar_t *operation=!path[33]?(get?L"ssh_read":post?L"ssh_write":del?L"ssh_close":NULL):
            post && !wcscmp(path+33,L"/read")?L"ssh_read":NULL;
        if (operation) *session_id=id;
        return operation;
    }
    return NULL;
}

static int route_index(const wchar_t *start,const wchar_t **end,int *out)
{
    if (!start[0] || (start[0]!=L'-' && (start[0]<L'0' || start[0]>L'9'))) return 0;
    wchar_t *after;
    errno=0;
    long value=wcstol(start,&after,10);
    if (errno || after==start || value<INT_MIN || value>INT_MAX || (*after && *after!=L'/')) return 0;
    *end=after;*out=(int)value;return 1;
}

int asb_api_snapshot_route(const char *method,const wchar_t *path,int *snapshot,int *branch)
{
    *snapshot=-1;*branch=-1;
    if (!wcscmp(path,L"snapshots")) return !strcmp(method,"GET")?1:!strcmp(method,"POST")?2:0;
    if (wcsncmp(path,L"snapshots/",10)) return 0;
    const wchar_t *end;
    if (!route_index(path+10,&end,snapshot) || (*snapshot<0 && *snapshot!=-2)) return -1;
    if (!*end) {
        if (!strcmp(method,"DELETE")) return *snapshot>=0?3:-1;
        return !strcmp(method,"PUT")?4:0;
    }
    if (wcsncmp(end,L"/branches/",10) || !route_index(end+10,&end,branch) || *end || *branch<0) return -1;
    return !strcmp(method,"DELETE")?5:0;
}

void asb_api_write_version(ApiJsonBuffer *b,const char *version,int windows_host,int metal)
{
    if (!version) { b->failed=1;return; }
    api_json_text(b,"{\"product\":\"AppSandbox\",\"version\":");
    api_json_quote(b,version);
    api_json_text(b,",\"apiVersion\":\"" ASB_API_VERSION "\",\"hostOs\":");
    api_json_text(b,windows_host?"\"Windows\",\"capabilities\":{\"snapshots\":true":"\"macOS\",\"capabilities\":{\"snapshots\":false");
    api_json_text(b,",\"templates\":true,\"screenshots\":true,\"input\":true,\"sshSessions\":true,\"gpuSelection\":");
    api_json_text(b,windows_host || metal?"true":"false");
    if (!windows_host) api_json_text(b,metal?",\"metalGpuMemory\":true":",\"metalGpuMemory\":false");
    api_json_text(b,",\"diskResize\":true,\"fileTransfers\":true,\"guestOs\":[\"windows11\",\"ubuntu2604lts\"");
    if (!windows_host) api_json_text(b,",\"macos27\"");
    api_json_text(b,"],\"guestOsNames\":{\"windows11\":\"Windows 11\",\"ubuntu2604lts\":\"Ubuntu 26.04 LTS\"");
    if (!windows_host) api_json_text(b,",\"macos27\":\"macOS 27\"");
    api_json_text(b,windows_host?
        "},\"templateGuestOs\":[\"windows11\"],\"networkModes\":[0,1,2,3]}}":
        "},\"templateGuestOs\":[\"windows11\",\"macos27\"],\"networkModes\":[" ASB_STRING(ASB_API_NETWORK_NAT) "]}}");
}

uint32_t asb_api_guest_support(int windows_host,const wchar_t *os_type,int is_template)
{
    const AsbApiGuestOs *guest=asb_api_guest_os(os_type);
    if (!guest) return ASB_INVALID;
    if (!wcscmp(guest->backend,L"Windows")) return 0;
    if (!wcscmp(guest->backend,L"Linux")) return is_template?ASB_CALL_NOT_IMPLEMENTED:ASB_OK;
    if (!wcscmp(guest->backend,L"macOS")) return windows_host?ASB_CALL_NOT_IMPLEMENTED:ASB_OK;
    return ASB_INVALID;
}
