#include "api_json.h"
#include <wchar.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TRUE 1
#define FALSE 0
#define ARRAYSIZE(a) (sizeof(a)/sizeof((a)[0]))

static void space(ApiJson *j)
{
    while (j->text[j->pos] && wcschr(L" \t\n\r",j->text[j->pos])) ++j->pos;
}

static int hex(wchar_t c)
{
    return c>=L'0' && c<=L'9'?c-L'0':c>=L'a' && c<=L'f'?c-L'a'+10:c>=L'A' && c<=L'F'?c-L'A'+10:-1;
}

static int string_end(ApiJson *j)
{
    ++j->pos;
    while (j->text[j->pos] && j->text[j->pos]!=L'"') {
        wchar_t c=j->text[j->pos++];
        if (c<32) return FALSE;
        if (c==L'\\') {
            c=j->text[j->pos++];
            if (!c) return FALSE;
            if (c==L'u') {
                for (int i=0;i<4;++i) if (hex(j->text[j->pos++])<0) return FALSE;
            } else if (!wcschr(L"\"\\/bfnrt",c)) return FALSE;
        }
    }
    return j->text[j->pos++]==L'"';
}

static int value(ApiJson *j,int depth)
{
    if (depth>32 || j->count>=j->capacity) return -1;
    space(j);
    int index=j->count++;
    ApiJsonToken *t=&j->tokens[index];
    t->start=j->pos;
    wchar_t c=j->text[j->pos];
    if (c==L'{' || c==L'[') {
        t->type=c==L'{'?API_JSON_OBJECT:API_JSON_ARRAY;
        wchar_t end=c==L'{'?L'}':L']';
        ++j->pos;
        space(j);
        if (j->text[j->pos]!=end) for (;;) {
            if (c==L'{') {
                int key=value(j,depth+1);
                if (key<0 || j->tokens[key].type!=API_JSON_STRING) return -1;
                space(j);
                if (j->text[j->pos++]!=L':') return -1;
            }
            if (value(j,depth+1)<0) return -1;
            space(j);
            if (j->text[j->pos]!=L',') break;
            ++j->pos;
        }
        if (j->text[j->pos++]!=end) return -1;
    } else if (c==L'"') {
        t->type=API_JSON_STRING;
        if (!string_end(j)) return -1;
    } else if (c==L'-' || (c>=L'0' && c<=L'9')) {
        t->type=API_JSON_NUMBER;
        if (c==L'-') ++j->pos;
        if (j->text[j->pos]==L'0') ++j->pos;
        else {
            if (j->text[j->pos]<L'1' || j->text[j->pos]>L'9') return -1;
            while (j->text[j->pos]>=L'0' && j->text[j->pos]<=L'9') ++j->pos;
        }
        if (j->text[j->pos]==L'.') {
            ++j->pos;
            if (j->text[j->pos]<L'0' || j->text[j->pos]>L'9') return -1;
            while (j->text[j->pos]>=L'0' && j->text[j->pos]<=L'9') ++j->pos;
        }
        if (j->text[j->pos]==L'e' || j->text[j->pos]==L'E') {
            ++j->pos;
            if (j->text[j->pos]==L'+' || j->text[j->pos]==L'-') ++j->pos;
            if (j->text[j->pos]<L'0' || j->text[j->pos]>L'9') return -1;
            while (j->text[j->pos]>=L'0' && j->text[j->pos]<=L'9') ++j->pos;
        }
    } else {
        const wchar_t *word=c==L't'?L"true":c==L'f'?L"false":L"null";
        t->type=c==L't'?API_JSON_TRUE:c==L'f'?API_JSON_FALSE:API_JSON_NULL;
        size_t n=wcslen(word);
        if (wcsncmp(j->text+j->pos,word,n)) return -1;
        j->pos+=(int)n;
    }
    t->end=j->pos;
    t->next=j->count;
    return index;
}

int api_json_parse(ApiJson *j,const wchar_t *text,ApiJsonToken *tokens,int capacity)
{
    *j=(ApiJson){text,tokens,0,capacity,0};
    if (value(j,0)!=0) return FALSE;
    space(j);
    return !text[j->pos];
}

int api_json_string(const ApiJson *j,int token,wchar_t *out,size_t capacity)
{
    if (token<0 || token>=j->count || j->tokens[token].type!=API_JSON_STRING || !capacity) return FALSE;
    const ApiJsonToken *t=&j->tokens[token];
    size_t n=0;
    for (int p=t->start+1;p<t->end-1;) {
        wchar_t c=j->text[p++];
        if (c==L'\\') {
            c=j->text[p++];
            if (c==L'u') {
                unsigned unit=0;
                for (int i=0;i<4;++i) unit=(unit<<4)|(unsigned)hex(j->text[p++]);
                c=(wchar_t)unit;
            } else {
                static const wchar_t escapes[]=L"\"\\/bfnrt";
                const wchar_t *esc=wcschr(escapes,c);
                if (!esc) return FALSE;
                c=L"\"\\/\b\f\n\r\t"[esc-escapes];
            }
        }
        if (!c || n+1>=capacity) return FALSE;
        out[n++]=c;
    }
    out[n]=0;
    return TRUE;
}

char *api_json_string_utf8(const ApiJson *json,int token)
{
    if (token<0 || token>=json->count || json->tokens[token].type!=API_JSON_STRING) { errno=EINVAL;return NULL; }
    size_t capacity=(size_t)(json->tokens[token].end-json->tokens[token].start)+1;
    wchar_t *decoded=calloc(capacity,sizeof(*decoded));
    if (!decoded) { errno=ENOMEM;return NULL; }
    errno=0;
    char *result=api_json_string(json,token,decoded,capacity)?api_json_narrow(decoded,wcslen(decoded)):NULL;
    int error=errno;
    free(decoded);
    if (!result) errno=error==ENOMEM?ENOMEM:EILSEQ;
    return result;
}

int api_json_field(const ApiJson *j,int object,const wchar_t *key)
{
    if (object<0 || object>=j->count || j->tokens[object].type!=API_JSON_OBJECT) return -1;
    wchar_t name[ASB_API_KEY_CAPACITY];
    int found=-1;
    for (int i=object+1;i<j->tokens[object].next;) {
        int field=i;
        i=j->tokens[i].next;
        if (i>=j->tokens[object].next) return -1;
        if (api_json_string(j,field,name,ARRAYSIZE(name)) && !wcscmp(name,key)) {
            if (found>=0) return -2;
            found=i;
        }
        i=j->tokens[i].next;
    }
    return found;
}

int api_json_int(const ApiJson *j,int token,int *out)
{
    if (token<0 || token>=j->count || j->tokens[token].type!=API_JSON_NUMBER) return FALSE;
    wchar_t *end;
    errno=0;
    long n=wcstol(j->text+j->tokens[token].start,&end,10);
    if (errno || end!=j->text+j->tokens[token].end || n<INT_MIN || n>INT_MAX) return FALSE;
    *out=(int)n;
    return TRUE;
}

int api_json_bool(const ApiJson *j,int token,int *out)
{
    if (token<0 || token>=j->count || (j->tokens[token].type!=API_JSON_TRUE && j->tokens[token].type!=API_JSON_FALSE)) return FALSE;
    *out=j->tokens[token].type==API_JSON_TRUE;
    return TRUE;
}

static int get_field(const wchar_t *text,const wchar_t *key,int type,void *out,size_t capacity)
{
    ApiJson json;ApiJsonToken *tokens=calloc(ASB_API_JSON_TOKENS,sizeof(*tokens));
    if (!tokens) return 0;
    int result=0;
    if (api_json_parse(&json,text && text[0]?text:L"{}",tokens,ASB_API_JSON_TOKENS)) {
        int token=api_json_field(&json,0,key);
        result=type==API_JSON_STRING?api_json_string(&json,token,out,capacity):
            type==API_JSON_NUMBER?api_json_int(&json,token,out):
            type==API_JSON_TRUE?api_json_bool(&json,token,out):token>=0;
    }
    free(tokens);return result;
}

int api_json_get_string(const wchar_t *text,const wchar_t *key,wchar_t *out,size_t capacity)
{
    return get_field(text,key,API_JSON_STRING,out,capacity);
}

int api_json_get_int(const wchar_t *text,const wchar_t *key,int *out)
{
    return get_field(text,key,API_JSON_NUMBER,out,0);
}

int api_json_get_bool(const wchar_t *text,const wchar_t *key,int *out)
{
    return get_field(text,key,API_JSON_TRUE,out,0);
}

int api_json_has_key(const wchar_t *text,const wchar_t *key)
{
    return get_field(text,key,0,NULL,0);
}

size_t api_json_escape_string(const wchar_t *text, wchar_t *out, size_t capacity)
{
    static const wchar_t digits[] = L"0123456789abcdef";
    size_t length = 0;
    if (!capacity) return 0;

    for (; *text; ++text) {
        wchar_t c = *text;
        size_t width = (unsigned)c < L' ' ? 6 : (c == L'"' || c == L'\\') ? 2 : 1;
        if (width >= capacity - length) {
            out[0] = L'\0';
            return 0;
        }
        if (width == 6) {
            out[length++] = L'\\';
            out[length++] = L'u';
            out[length++] = L'0';
            out[length++] = L'0';
            out[length++] = digits[c >> 4];
            out[length++] = digits[c & 15];
        } else {
            if (width == 2) out[length++] = L'\\';
            out[length++] = c;
        }
    }
    out[length] = L'\0';
    return length;
}

void api_json_append(ApiJsonBuffer *b,const char *text,size_t size)
{
    if (b->failed || size>SIZE_MAX-b->length-1 || (b->limit && (size>=b->limit || b->length>=b->limit-size))) { b->failed=1;return; }
    size_t required=b->length+size+1;
    if (required>b->capacity) {
        size_t capacity=b->capacity?b->capacity:256;
        while (capacity<required) {
            if (capacity>SIZE_MAX/2) { b->failed=1;return; }
            capacity*=2;
        }
        char *allocation=realloc(b->bytes,capacity);
        if (!allocation) { b->failed=1;return; }
        b->bytes=allocation;b->capacity=capacity;
    }
    memcpy(b->bytes+b->length,text,size);b->length+=size;b->bytes[b->length]=0;
}
void api_json_text(ApiJsonBuffer *b,const char *value) { api_json_append(b,value,strlen(value)); }
char *api_json_finish(ApiJsonBuffer *b)
{
    if (b->failed) { free(b->bytes);return NULL; }
    if (!b->bytes) api_json_text(b,"");
    return b->bytes;
}
void api_json_quote(ApiJsonBuffer *b,const char *value)
{
    api_json_text(b,"\"");
    for (const unsigned char *p=(const unsigned char *)value;*p;++p) {
        if (*p=='"' || *p=='\\') { api_json_text(b,"\\");api_json_append(b,(const char *)p,1); }
        else if (*p<32) { char escaped[7];snprintf(escaped,sizeof(escaped),"\\u%04x",*p);api_json_text(b,escaped); }
        else api_json_append(b,(const char *)p,1);
    }
    api_json_text(b,"\"");
}

wchar_t *api_json_wide(const char *value)
{
    size_t length=strlen(value),position=0;
    wchar_t *result=calloc(length+1,sizeof(*result));
    if (!result) { errno=ENOMEM;return NULL; }
    for (size_t i=0;i<length;) {
        unsigned c=(unsigned char)value[i++],minimum=0,count=0;
        if (c<0x80) {}
        else if ((c&0xe0)==0xc0) { c&=31;count=1;minimum=0x80; }
        else if ((c&0xf0)==0xe0) { c&=15;count=2;minimum=0x800; }
        else if ((c&0xf8)==0xf0) { c&=7;count=3;minimum=0x10000; }
        else goto failed;
        if (i+count>length) goto failed;
        while (count--) {
            unsigned next=(unsigned char)value[i++];
            if ((next&0xc0)!=0x80) goto failed;
            c=(c<<6)|(next&63);
        }
        if (c<minimum || c>0x10ffff || (c>=0xd800 && c<=0xdfff)) goto failed;
#if WCHAR_MAX <= 0xffff
        if (c>=0x10000) { c-=0x10000;result[position++]=(wchar_t)(0xd800+(c>>10));c=0xdc00+(c&1023); }
#endif
        result[position++]=(wchar_t)c;
    }
    return result;
failed:
    free(result);errno=EILSEQ;return NULL;
}
void api_json_append_wide(ApiJsonBuffer *b,const wchar_t *value,size_t length)
{
    for (size_t i=0;i<length;++i) {
        unsigned c=(unsigned)value[i];char bytes[4];size_t count;
        if (c>=0xd800 && c<=0xdbff) {
            if (++i>=length || value[i]<0xdc00 || value[i]>0xdfff) { b->failed=1;break; }
            c=0x10000+((c-0xd800)<<10)+(unsigned)value[i]-0xdc00;
        } else if (c>=0xdc00 && c<=0xdfff) { b->failed=1;break; }
        if (c<0x80) { bytes[0]=(char)c;count=1; }
        else if (c<0x800) { bytes[0]=(char)(0xc0|(c>>6));bytes[1]=(char)(0x80|(c&63));count=2; }
        else if (c<0x10000) { bytes[0]=(char)(0xe0|(c>>12));bytes[1]=(char)(0x80|((c>>6)&63));bytes[2]=(char)(0x80|(c&63));count=3; }
        else if (c<=0x10ffff) { bytes[0]=(char)(0xf0|(c>>18));bytes[1]=(char)(0x80|((c>>12)&63));bytes[2]=(char)(0x80|((c>>6)&63));bytes[3]=(char)(0x80|(c&63));count=4; }
        else { b->failed=1;break; }
        api_json_append(b,bytes,count);
    }
}
char *api_json_narrow(const wchar_t *value,size_t length)
{
    ApiJsonBuffer b={0};
    api_json_append_wide(&b,value,length);
    return api_json_finish(&b);
}
