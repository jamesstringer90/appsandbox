#pragma once
#include <stddef.h>
#include <wchar.h>

#define ASB_API_JSON_TOKENS 8192
#define ASB_API_KEY_CAPACITY 128

enum { API_JSON_OBJECT=1,API_JSON_ARRAY,API_JSON_STRING,API_JSON_NUMBER,API_JSON_TRUE,API_JSON_FALSE,API_JSON_NULL };
typedef struct { int type,start,end,next; } ApiJsonToken;
typedef struct { const wchar_t *text;ApiJsonToken *tokens;int count,capacity,pos; } ApiJson;
int api_json_parse(ApiJson *json,const wchar_t *text,ApiJsonToken *tokens,int capacity);
int api_json_field(const ApiJson *json,int object,const wchar_t *key);
int api_json_string(const ApiJson *json,int token,wchar_t *out,size_t capacity);
char *api_json_string_utf8(const ApiJson *json,int token);
int api_json_int(const ApiJson *json,int token,int *value);
int api_json_bool(const ApiJson *json,int token,int *value);
int api_json_get_string(const wchar_t *text,const wchar_t *key,wchar_t *out,size_t capacity);
int api_json_get_int(const wchar_t *text,const wchar_t *key,int *out);
int api_json_get_bool(const wchar_t *text,const wchar_t *key,int *out);
int api_json_has_key(const wchar_t *text,const wchar_t *key);
size_t api_json_escape_string(const wchar_t *text,wchar_t *out,size_t capacity);

typedef struct { char *bytes;size_t length,capacity;int failed;size_t limit; } ApiJsonBuffer;
void api_json_append(ApiJsonBuffer *,const char *,size_t);
void api_json_text(ApiJsonBuffer *,const char *);
void api_json_quote(ApiJsonBuffer *,const char *);
char *api_json_finish(ApiJsonBuffer *);

wchar_t *api_json_wide(const char *);
void api_json_append_wide(ApiJsonBuffer *,const wchar_t *,size_t);
char *api_json_narrow(const wchar_t *,size_t);
