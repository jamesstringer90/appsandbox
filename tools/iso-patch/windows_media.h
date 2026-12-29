#pragma once

#include "image_download.h"
#include "target_arch.h"

#define WINDOWS_ROOT_URL "https://www.microsoft.com/pki/certs/MicRooCerAut2011_2011_03_22.crt"
#define WINDOWS_ROOT_HASH "847df6a78497943f27fc72eb93f9a637320a02b561d0a91b09e87a7807ed7c61"
#define WINDOWS_UPDATE_URL "https://fe3.delivery.mp.microsoft.com/UpdateMetadataService/updates/search/v1/bydeviceinfo/"
#define WINDOWS_UPDATE_BODY "{\"Products\":\"PN=Windows.Products.Cab.amd64&V=0.0.0.0\",\"DeviceAttributes\":\"DUScan=1;OSVersion=10.0.26100.1\"}"
#if IP_IS_ARM64
#define WINDOWS_ARCH "ARM64"
#else
#define WINDOWS_ARCH "x64"
#endif

typedef struct {
    char language[32], hash[65], url[2048];
    int64_t size;
    uint64_t version;
    int ambiguous;
} WindowsMedia;

typedef struct {
    WindowsMedia *items;
    size_t count;
} WindowsCatalog;

int windows_catalog_add(WindowsCatalog *catalog, const char *edition, const char *arch,
                        const char *language, const char *filename,
                        const char *url, const char *hash, const char *size);
int windows_catalog_read(WindowsCatalog *catalog, const char *json, void *context,
                         int (*read_cab)(WindowsCatalog *, const char *, const char *, int, void *));
const WindowsMedia *windows_catalog_match(const WindowsCatalog *catalog, const char *language);
int windows_fetch_esd(const WindowsMedia *media, const sqfs_path_char *cache, sqfs_path_char *path);
#ifdef _WIN32
int windows_host_media(WindowsMedia *media);
#endif
