#ifdef _WIN32
#define COBJMACROS
#define media_casecmp _stricmp
#else
#include <strings.h>
#define media_casecmp strcasecmp
#endif
#include "windows_media.h"
#include "../../src/core/api_json.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "ubuntu_archive.h"

static int delivery_url(const char *url, const char *host)
{
    if (!url || strpbrk(url, " \t\r\n\"#\\")) return 0;
    if (!strncmp(url, "http://", 7)) url += 7;
    else if (!strncmp(url, "https://", 8)) url += 8;
    else return 0;
    return !strncmp(url, host, strlen(host)) &&
           !strncmp(url + strlen(host), "/filestreamingservice/files/", sizeof("/filestreamingservice/files/")-1);
}

int windows_catalog_read(WindowsCatalog *catalog, const char *json, void *context,
                         int (*read_cab)(WindowsCatalog *, const char *, const char *, int, void *))
{
    ApiJson parser;
    ApiJsonToken *tokens = calloc(ASB_API_JSON_TOKENS, sizeof(*tokens));
    wchar_t *wide = json ? api_json_wide(json) : NULL;
    int status = -1;
    if (!tokens || !wide || !api_json_parse(&parser, wide, tokens, ASB_API_JSON_TOKENS) ||
        tokens[0].type != API_JSON_ARRAY) goto done;
    for (int i = 1; i < tokens[0].next; i = tokens[i].next) {
        int files = api_json_field(&parser, i, L"FileLocations");
        if (files < 0 || tokens[files].type != API_JSON_ARRAY) continue;
        for (int j = files+1; j < tokens[files].next; j = tokens[j].next) {
            wchar_t value[4096], hash[64];
            int size;
            if (!api_json_string(&parser, api_json_field(&parser,j,L"FileName"), value, 4096) ||
                wcscmp(value,L"products.cab") ||
                !api_json_string(&parser, api_json_field(&parser,j,L"ContentType"), value, 4096) ||
                wcscmp(value,L"Metadata")) continue;
            if (!api_json_string(&parser, api_json_field(&parser,j,L"Url"), value, 4096) ||
                !api_json_string(&parser, api_json_field(&parser,j,L"Digest"), hash, 64) ||
                !api_json_int(&parser, api_json_field(&parser,j,L"Size"), &size) ||
                size <= 0 || size > (4 << 20)) goto done;
            char *url = api_json_narrow(value, wcslen(value));
            char *digest = api_json_narrow(hash, wcslen(hash));
            int failed = !delivery_url(url, "tlu.dl.delivery.mp.microsoft.com") || !digest ||
                         read_cab(catalog, url, digest, size, context);
            free(url);
            free(digest);
            if (failed) goto done;
        }
    }
    status = catalog->count ? 0 : -1;
done:
    free(tokens);
    free(wide);
    return status;
}

static uint64_t media_version(const char *filename)
{
    char *p;
    if (!isdigit((unsigned char)*filename)) return 0;
    unsigned long long build = strtoull(filename, &p, 10);
    if (build > UINT32_MAX || *p++ != '.' || !isdigit((unsigned char)*p)) return 0;
    unsigned long long revision = strtoull(p, &p, 10);
    if (revision > UINT32_MAX || !*p || !strchr("._-", *p)) return 0;
    return (build << 32) | revision;
}

int windows_catalog_add(WindowsCatalog *catalog, const char *edition, const char *arch,
                        const char *language, const char *filename,
                        const char *url, const char *hash, const char *size)
{
    WindowsMedia candidate = {0};
    if (!edition || strcmp(edition, "Core") || !arch || media_casecmp(arch, WINDOWS_ARCH)) return 0;
    if (!language || !*language || strlen(language) >= sizeof candidate.language ||
        !filename || strlen(filename) < 5 || !delivery_url(url,"dl.delivery.mp.microsoft.com") ||
        strlen(url) >= sizeof candidate.url || !hash || strlen(hash) != 64 ||
        !size || !*size || strspn(size,"0123456789") != strlen(size)) return 0;
    const char *name = strrchr(url, '/');
    if (!name || strcmp(name+1,filename) || strcmp(filename+strlen(filename)-4,".esd")) return 0;
    candidate.size = strtoll(size, NULL, 10);
    if (candidate.size <= 0 || candidate.size > (16LL << 30)) return 0;
    for (size_t i=0; language[i]; i++) {
        if (!isalnum((unsigned char)language[i]) && language[i]!='-') return 0;
        candidate.language[i] = (char)tolower((unsigned char)language[i]);
    }
    for (size_t i=0; i<64; i++) {
        if (!isxdigit((unsigned char)hash[i])) return 0;
        candidate.hash[i] = (char)tolower((unsigned char)hash[i]);
    }
    memcpy(candidate.url,url,strlen(url)+1);
    candidate.version = media_version(filename);
    for (size_t i=0; i<catalog->count; i++) {
        WindowsMedia *old = &catalog->items[i];
        if (strcmp(old->language,candidate.language)) continue;
        if ((!candidate.version || !old->version) && strcmp(old->hash,candidate.hash)) return -1;
        if (candidate.version > old->version) *old = candidate;
        else if (candidate.version == old->version && strcmp(candidate.hash,old->hash)) old->ambiguous = 1;
        return 0;
    }
    if (catalog->count >= 1024) return -1;
    WindowsMedia *items = realloc(catalog->items, (catalog->count+1)*sizeof(*items));
    if (!items) return -1;
    catalog->items = items;
    items[catalog->count++] = candidate;
    return 0;
}

const WindowsMedia *windows_catalog_match(const WindowsCatalog *catalog, const char *language)
{
    char tag[96];
    if (!language || !*language || strlen(language) >= sizeof tag) return NULL;
    size_t i;
    for (i = 0; language[i] && language[i] != '@'; i++)
        tag[i] = language[i] == '_' ? '-' : (char)tolower((unsigned char)language[i]);
    tag[i] = 0;
    size_t n = strcspn(tag, "-");
    const char *preferred = "en-us";
    if (!strncmp(tag, "zh", 2)) {
        int traditional = strstr(tag, "-hant") || strstr(tag, "-tw") || strstr(tag, "-hk") || strstr(tag, "-mo");
        preferred = traditional ? "zh-tw" : "zh-cn";
    } else if (!strncmp(tag, "fr", 2)) preferred = "fr-fr";
    else if (!strncmp(tag, "es", 2)) preferred = "es-mx";
    const WindowsMedia *best = NULL;
    for (i = 0; i < catalog->count; i++) {
        const WindowsMedia *entry = &catalog->items[i];
        if (!strcmp(tag, entry->language)) return entry;
        if (!strncmp(tag, entry->language, n) && entry->language[n] == '-' &&
            (!best || !strcmp(preferred, entry->language))) best = entry;
    }
    return best;
}

int windows_fetch_esd(const WindowsMedia *media, const sqfs_path_char *cache, sqfs_path_char *path)
{
    char name[sizeof media->hash + sizeof ".esd" - 1];
    if (!media->size || media->ambiguous) return -1;
    snprintf(name, sizeof name, "%s.esd", media->hash);
    if (ubuntu_archive_join(path, cache, name)) return -1;
    return image_download(path, media->hash, media->size, media->url, 1);
}

#ifdef _WIN32
#include <windows.h>
#include "prefetch_build_deps.h"
#include <wincrypt.h>
#include <shlwapi.h>
#include <xmllite.h>
#include "iso_patch_log.h"
#include "../../src/core/win_file_hash.h"
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "xmllite.lib")

static int read_products(WindowsCatalog *catalog, const wchar_t *path)
{
    IStream *stream = NULL;
    IXmlReader *reader = NULL;
    XmlNodeType type;
    HRESULT hr;
    int result = -1;
    if (FAILED(SHCreateStreamOnFileEx(path,STGM_READ | STGM_SHARE_DENY_WRITE,0,FALSE,NULL,&stream))) return -1;
    if (FAILED(CreateXmlReader(&IID_IXmlReader,(void **)&reader,NULL)) ||
        FAILED(IXmlReader_SetInput(reader,(IUnknown *)stream))) goto done;
    const wchar_t *fields[] = {L"Edition",L"Architecture",L"LanguageCode",L"FileName",L"FilePath",L"Sha256",L"Size"};
    char values[7][2048] = {0};
    int field = -1, in_file = 0;
    while ((hr=IXmlReader_Read(reader,&type)) == S_OK) {
        const wchar_t *value = NULL;
        if (type == XmlNodeType_Element || type == XmlNodeType_EndElement) {
            if (FAILED(IXmlReader_GetLocalName(reader,&value,NULL))) goto done;
            field = -1;
            if (!wcscmp(value,L"File")) {
                if (type == XmlNodeType_Element) {
                    memset(values,0,sizeof values);
                    in_file = 1;
                } else {
                    if (windows_catalog_add(catalog, values[0], values[1], values[2], values[3],
                                            values[4], values[5], values[6])) goto done;
                    in_file = 0;
                }
            } else if (in_file && type == XmlNodeType_Element) {
                for (int i=0;i<7;i++) if (!wcscmp(value,fields[i])) field=i;
            }
        } else if (type == XmlNodeType_Text && field >= 0) {
            if (FAILED(IXmlReader_GetValue(reader,&value,NULL)) ||
                !WideCharToMultiByte(CP_UTF8,0,value,-1,values[field],sizeof values[field],NULL,NULL)) goto done;
        }
    }
    if (hr == S_FALSE) result = 0;
done:
    if (reader) IXmlReader_Release(reader);
    IStream_Release(stream);
    return result;
}

typedef struct {
    wchar_t temp[MAX_PATH], system[MAX_PATH];
} CatalogPaths;

static int read_cab(WindowsCatalog *catalog,const char *url,const char *digest,int size,void *context)
{
    CatalogPaths *paths = context;
    wchar_t cab[MAX_PATH],xml[MAX_PATH],cmd[6144];
    char output[512];
    BYTE expected[32],actual[32];
    DWORD length = sizeof(expected);
    if (!CryptStringToBinaryA(digest,0,CRYPT_STRING_BASE64,expected,&length,NULL,NULL) || length != sizeof(expected) ||
        swprintf_s(cab,MAX_PATH,L"%s\\products.cab",paths->temp)<0 ||
        swprintf_s(xml,MAX_PATH,L"%s\\products.xml",paths->temp)<0 ||
        swprintf_s(cmd,ARRAYSIZE(cmd),L"\"%s\\curl.exe\" -q -fsS --globoff --max-time 30 --max-filesize %d -o \"%s\" \"%S\"",
                   paths->system,size,cab,url)<0 || run_command_capture(cmd,output,sizeof(output))) return -1;
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(cab,GetFileExInfoStandard,&info) || info.nFileSizeHigh || info.nFileSizeLow!=(DWORD)size ||
        !asb_file_sha256(cab,actual) || memcmp(expected,actual,sizeof actual)) return -1;
    if (swprintf_s(cmd,ARRAYSIZE(cmd),L"\"%s\\tar.exe\" -xf \"%s\" -C \"%s\" products.xml",
                   paths->system,cab,paths->temp)<0 || run_command_capture(cmd,output,sizeof(output))) return -1;
    return read_products(catalog,xml);
}

int windows_host_media(WindowsMedia *media)
{
    CatalogPaths paths;
    WindowsCatalog catalog = {0};
    wchar_t cert[MAX_PATH],body[MAX_PATH],cmd[4096];
    char *json = NULL, pem[32768], output[512], hash[65];
    BYTE der[16384];
    DWORD len = sizeof(pem);
    int result = -1;
    if (!GetSystemDirectoryW(paths.system,MAX_PATH) || ubuntu_archive_temp_dir(paths.temp)) return -1;
    if (swprintf_s(cert,MAX_PATH,L"%s\\update.crt",paths.temp)<0 ||
        swprintf_s(body,MAX_PATH,L"%s\\query.json",paths.temp)<0 ||
        swprintf_s(cmd,ARRAYSIZE(cmd),L"\"%s\\curl.exe\" -q -fsS --globoff --max-time 30 --max-filesize 16384 -o \"%s\" %S",
                   paths.system,cert,WINDOWS_ROOT_URL)<0 || run_command_capture(cmd,output,sizeof(output)) ||
        prefetch_sha256_file(cert,hash) || strcmp(hash,WINDOWS_ROOT_HASH)) goto done;
    FILE *file;
    if (_wfopen_s(&file,cert,L"rb")) goto done;
    size_t n = fread(der,1,sizeof der,file);
    fclose(file);
    if (!CryptBinaryToStringA(der,(DWORD)n,CRYPT_STRING_BASE64HEADER,pem,&len) ||
        _wfopen_s(&file,cert,L"wb")) goto done;
    fputs(pem,file);
    if (fclose(file) || _wfopen_s(&file,body,L"wb")) goto done;
    fputs(WINDOWS_UPDATE_BODY,file);
    if (fclose(file)) goto done;
    json = malloc(4*1024*1024+1);
    if (!json || swprintf_s(cmd,ARRAYSIZE(cmd),
        L"\"%s\\curl.exe\" -q -fsS --globoff --max-time 30 --max-filesize 4194304 --cacert \"%s\" -H \"Content-Type: application/json\" -H \"Accept: application/json\" --data \"@%s\" %S",
        paths.system,cert,body,WINDOWS_UPDATE_URL)<0 || run_command_capture(cmd,json,4*1024*1024+1) ||
        windows_catalog_read(&catalog,json,&paths,read_cab)) goto done;
    ULONG count = 0, length = 0;
    const WindowsMedia *selected = NULL;
    GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, NULL, &length);
    wchar_t *languages = calloc(length + 1, sizeof(wchar_t));
    if (languages && GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, languages, &length)) {
        for (wchar_t *p = languages; *p && !selected; p += wcslen(p) + 1) {
            char tag[LOCALE_NAME_MAX_LENGTH];
            if (WideCharToMultiByte(CP_UTF8, 0, p, -1, tag, sizeof tag, NULL, NULL))
                selected = windows_catalog_match(&catalog, tag);
        }
    }
    free(languages);
    if (!selected) selected = windows_catalog_match(&catalog, "en-US");
    if (!selected || selected->ambiguous) goto done;
    *media = *selected;
    log_msg(L"Microsoft Windows 11 Home %S %S", WINDOWS_ARCH, media->language);
    result = 0;
done:
    free(catalog.items);
    free(json);
    ubuntu_archive_remove_tree(paths.temp);
    return result;
}
#endif
