/* ubuntu_vhdx.c - direct Ubuntu ISO -> bootable VHDX.
 *
 * Pipeline:
 *   1. mount ISO via VirtDisk -> drive letter
 *   2. create + attach fixed VHDX -> physical disk handle
 *   3. write GPT: ESP (512 MiB) + Linux root (rest)
 *   4. open ext4 writer on root partition
 *   5. stream casper/minimal.squashfs -> rootfs (producer + N decompress
 *      workers + writer-consumer)
 *   6. extract grub-efi-<arch>-bin/-signed + shim-signed .debs from ISO
 *      pool/ -> stage into rootfs at /usr/lib/{grub,shim}/...
 *   7. write /etc/fstab, /boot/grub/grub.cfg (bootstrap), first-boot service
 *   8. close ext4 writer
 *   9. find + mount ESP, format FAT32, install signed shim+grub from
 *      .debs, write tiny redirect grub.cfg
 *   10. detach VHDX -> done
 *
 * Self-contained: only uses iso-patch's logging (log_msg/log_err/...) and
 * the vendored engine (ext4 / squashfs / xz). Volume + process helpers
 * are inline here (small, parallel to iso-patch's Windows-side ones).
 */

#include "ubuntu_vhdx.h"
#include "ubuntu_media.h"
#include "image_download.h"
#include "ubuntu_root.h"
#include "ubuntu_archive.h"
#include "prefetch_build_deps.h"
#include "iso_patch_log.h"
#include "engine/ext4.h"
#include "engine/squashfs.h"
#include "engine/log.h"
#include "target_arch.h"

#include <windows.h>
#include <virtdisk.h>
#include <winioctl.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#pragma comment(lib, "virtdisk.lib")
#pragma comment(lib, "ole32.lib")

#define ESP_SIZE_BYTES   (UBUNTU_ESP_MIB * 1024ULL * 1024ULL)

/* VHDX vendor GUID (Microsoft). */
static const GUID VHDX_VENDOR_MS_LOCAL = {
    0xec984aec, 0xa0f9, 0x47e9,
    { 0x90, 0x1f, 0x71, 0x41, 0x5a, 0x66, 0x34, 0x5b }
};

/* GPT partition type GUIDs. */
static const GUID GUID_EFI_SYSTEM = {
    0xc12a7328, 0xf81f, 0x11d2,
    { 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b }
};
static const GUID GUID_LINUX_FS = {
    0x0fc63daf, 0x8483, 0x4772,
    { 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 }
};

/* ======================================================================
 *  Small helpers (analogues of iso-patch.c's static helpers — duplicated
 *  here to keep ubuntu_vhdx.c self-contained and not destabilise the
 *  Windows path).
 * ====================================================================== */

static DWORD u_get_disk_number_from_path(const wchar_t *phys_path)
{
    size_t len = wcslen(phys_path);
    while (len > 0 && phys_path[len - 1] >= L'0' && phys_path[len - 1] <= L'9')
        len--;
    return (DWORD)_wtoi(phys_path + len);
}

static DWORD u_snapshot_cdrom_drives(void)
{
    DWORD mask = 0;
    wchar_t root[4] = L"A:\\";
    for (int i = 0; i < 26; i++) {
        root[0] = (wchar_t)(L'A' + i);
        if (GetDriveTypeW(root) == DRIVE_CDROM)
            mask |= (1u << i);
    }
    return mask;
}


static BOOL u_create_temp_mount_dir(const wchar_t *prefix,
                                    wchar_t *path, size_t path_len)
{
    wchar_t temp_dir[MAX_PATH];
    if (GetTempPathW(MAX_PATH, temp_dir) == 0) return FALSE;
    swprintf_s(path, path_len, L"%s%s_%u\\",
               temp_dir, prefix, GetCurrentProcessId());
    if (!CreateDirectoryW(path, NULL)) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    }
    return TRUE;
}

/* Find the volume corresponding to a given partition on a given disk.
 * Polls up to ~10 s waiting for the volume manager to publish it. */
static BOOL u_find_partition_volume(DWORD disk_number, uint64_t partition_offset,
                                    wchar_t *out_vol, size_t out_cap)
{
    for (int attempt = 0; attempt < 50; attempt++) {
        wchar_t vol[64];
        HANDLE fh = FindFirstVolumeW(vol, ARRAYSIZE(vol));
        if (fh == INVALID_HANDLE_VALUE) return FALSE;
        do {
            size_t n = wcslen(vol);
            wchar_t open_path[64];
            wcsncpy_s(open_path, ARRAYSIZE(open_path), vol, _TRUNCATE);
            if (n > 0 && open_path[n - 1] == L'\\') open_path[n - 1] = 0;

            HANDLE vh = CreateFileW(open_path, 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, OPEN_EXISTING, 0, NULL);
            if (vh == INVALID_HANDLE_VALUE) continue;

            BYTE buf[512];
            DWORD br = 0;
            BOOL ok = DeviceIoControl(vh, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                                      NULL, 0, buf, sizeof(buf), &br, NULL);
            CloseHandle(vh);
            if (!ok) continue;

            VOLUME_DISK_EXTENTS *ext = (VOLUME_DISK_EXTENTS *)buf;
            for (DWORD i = 0; i < ext->NumberOfDiskExtents; i++) {
                if (ext->Extents[i].DiskNumber == disk_number &&
                    (uint64_t)ext->Extents[i].StartingOffset.QuadPart == partition_offset) {
                    FindVolumeClose(fh);
                    wcsncpy_s(out_vol, out_cap, vol, _TRUNCATE);
                    return TRUE;
                }
            }
        } while (FindNextVolumeW(fh, vol, ARRAYSIZE(vol)));
        FindVolumeClose(fh);
        Sleep(200);
    }
    return FALSE;
}

static BOOL u_mount_volume_to_dir(const wchar_t *vol, const wchar_t *dir)
{
    return SetVolumeMountPointW(dir, vol);
}

static BOOL u_unmount_volume_from_dir(const wchar_t *dir)
{
    return DeleteVolumeMountPointW(dir);
}

static BOOL u_format_fat32(const wchar_t *mount_dir, const wchar_t *label)
{
    wchar_t cmd[2 * MAX_PATH + 64], clean[MAX_PATH], sys_dir[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return FALSE;
    wcscpy_s(clean, MAX_PATH, mount_dir);
    size_t cl = wcslen(clean);
    if (cl > 0 && clean[cl - 1] == L'\\') clean[cl - 1] = 0;
    if (swprintf_s(cmd, ARRAYSIZE(cmd), L"\"%ls\\format.com\" \"%ls\" /FS:FAT32 /Q /Y /V:%ls",
               sys_dir, clean, label) < 0) return FALSE;
    return ubuntu_run_windows_command(cmd) == 0;
}

/* ======================================================================
 *  Linux GPT layout writer.
 *  ESP (FAT32) at 1 MiB, default 512 MiB.
 *  Linux root (ext4) after ESP, to (disk_end - 1 MiB).
 * ====================================================================== */

typedef struct {
    uint64_t esp_offset;       /* bytes */
    uint64_t esp_length;       /* bytes */
    uint64_t root_offset;      /* bytes */
    uint64_t root_length;      /* bytes */
} linux_gpt_layout_t;

/* Write a protective-MBR + primary/backup GPT for the Gen2 VHDX.
 * Notable correctness points (each was a boot-breaker if wrong):
 *   - NPART=4 (multiple-of-4 required by Windows; last 2 zeroed)
 *   - RewritePartition=TRUE on each active entry
 *   - Gpt.MaxPartitionCount=128 on CREATE_DISK and layout
 *   - Gpt.StartingUsableOffset + UsableLength on layout
 *   - NO IOCTL_DISK_UPDATE_PROPERTIES after SET_DRIVE_LAYOUT_EX
 *     (caller does it post-ext4 writes; calling here triggers volume-mgr
 *      rescan that LOCKS the disk and silently breaks subsequent
 *      WriteFile to the physical disk handle — that was the root cause
 *      of the "non-bootable VHDX" we were debugging.) */
static BOOL apply_linux_gpt_layout(HANDLE disk_handle,
                                    uint64_t total_bytes,
                                    uint64_t esp_size_bytes,
                                    linux_gpt_layout_t *out_layout)
{
    DWORD bytes;
    const uint64_t SECTOR_BYTES = 512ULL;
    const uint64_t ONE_MIB      = 1024ULL * 1024ULL;
    const uint64_t ALIGN_LBA    = ONE_MIB / SECTOR_BYTES;   /* 2048 */
    const uint64_t GPT_RESERVED = 34;

    if (total_bytes < esp_size_bytes + (16ULL * ONE_MIB)) {
        log_err(L"disk too small: %llu < esp(%llu) + 16MiB",
                (unsigned long long)total_bytes,
                (unsigned long long)esp_size_bytes);
        return FALSE;
    }

    uint64_t total_sectors = total_bytes / SECTOR_BYTES;
    uint64_t esp_sectors   = esp_size_bytes / SECTOR_BYTES;
    uint64_t first_usable  = ALIGN_LBA;
    uint64_t last_usable   = total_sectors - GPT_RESERVED;

    uint64_t esp_start_lba  = first_usable;
    uint64_t esp_end_lba    = esp_start_lba + esp_sectors - 1;
    uint64_t root_start_lba = ((esp_end_lba + 1 + ALIGN_LBA - 1) / ALIGN_LBA) * ALIGN_LBA;
    uint64_t root_end_lba   = last_usable - 1;

    GUID disk_guid, esp_part_guid, root_part_guid;
    if (CoCreateGuid(&disk_guid)      != S_OK ||
        CoCreateGuid(&esp_part_guid)  != S_OK ||
        CoCreateGuid(&root_part_guid) != S_OK) {
        log_err(L"CoCreateGuid failed");
        return FALSE;
    }

    /* ---- Step 1: IOCTL_DISK_CREATE_DISK (initialise as GPT). ---- */
    {
        CREATE_DISK cd;
        ZeroMemory(&cd, sizeof(cd));
        cd.PartitionStyle = PARTITION_STYLE_GPT;
        cd.Gpt.DiskId = disk_guid;
        cd.Gpt.MaxPartitionCount = 128;
        if (!DeviceIoControl(disk_handle, IOCTL_DISK_CREATE_DISK,
                             &cd, sizeof(cd), NULL, 0, &bytes, NULL)) {
            log_err(L"IOCTL_DISK_CREATE_DISK failed: %lu", GetLastError());
            return FALSE;
        }
    }

    /* ---- Step 2: IOCTL_DISK_UPDATE_PROPERTIES (clear cached layout). ---- */
    DeviceIoControl(disk_handle, IOCTL_DISK_UPDATE_PROPERTIES,
                    NULL, 0, NULL, 0, &bytes, NULL);

    /* ---- Step 3: IOCTL_DISK_SET_DRIVE_LAYOUT_EX with 4 partition slots
       (2 real, 2 zeroed — Windows requires PartitionCount be a multiple
       of 4 and reads 4 entries minimum). ---- */
    const DWORD NPART = 4;
    size_t layout_size = sizeof(DRIVE_LAYOUT_INFORMATION_EX) +
                         (NPART - 1) * sizeof(PARTITION_INFORMATION_EX);
    DRIVE_LAYOUT_INFORMATION_EX *layout =
        (DRIVE_LAYOUT_INFORMATION_EX *)calloc(1, layout_size);
    if (!layout) return FALSE;

    layout->PartitionStyle = PARTITION_STYLE_GPT;
    layout->PartitionCount = NPART;
    layout->Gpt.DiskId = disk_guid;
    layout->Gpt.StartingUsableOffset.QuadPart =
        (LONGLONG)(first_usable * SECTOR_BYTES);
    layout->Gpt.UsableLength.QuadPart =
        (LONGLONG)((last_usable - first_usable + 1) * SECTOR_BYTES);
    layout->Gpt.MaxPartitionCount = 128;

    PARTITION_INFORMATION_EX *p;

    /* Partition 0: ESP (FAT32). */
    p = &layout->PartitionEntry[0];
    p->PartitionStyle = PARTITION_STYLE_GPT;
    p->StartingOffset.QuadPart  = (LONGLONG)(esp_start_lba * SECTOR_BYTES);
    p->PartitionLength.QuadPart = (LONGLONG)((esp_end_lba - esp_start_lba + 1) * SECTOR_BYTES);
    p->PartitionNumber = 1;
    p->RewritePartition = TRUE;
    p->Gpt.PartitionType = GUID_EFI_SYSTEM;
    p->Gpt.PartitionId   = esp_part_guid;
    p->Gpt.Attributes    = 0;
    wcsncpy_s(p->Gpt.Name, ARRAYSIZE(p->Gpt.Name),
              L"EFI System Partition", _TRUNCATE);

    /* Partition 1: Linux root (ext4 placeholder). */
    p = &layout->PartitionEntry[1];
    p->PartitionStyle = PARTITION_STYLE_GPT;
    p->StartingOffset.QuadPart  = (LONGLONG)(root_start_lba * SECTOR_BYTES);
    p->PartitionLength.QuadPart = (LONGLONG)((root_end_lba - root_start_lba + 1) * SECTOR_BYTES);
    p->PartitionNumber = 2;
    p->RewritePartition = TRUE;
    p->Gpt.PartitionType = GUID_LINUX_FS;
    p->Gpt.PartitionId   = root_part_guid;
    p->Gpt.Attributes    = 0;
    wcsncpy_s(p->Gpt.Name, ARRAYSIZE(p->Gpt.Name),
              L"Linux root", _TRUNCATE);

    /* Partitions 2 and 3: zeroed (all-zero type GUID = unused entry). */
    layout->PartitionEntry[2].PartitionStyle = PARTITION_STYLE_GPT;
    layout->PartitionEntry[3].PartitionStyle = PARTITION_STYLE_GPT;

    if (!DeviceIoControl(disk_handle, IOCTL_DISK_SET_DRIVE_LAYOUT_EX,
                         layout, (DWORD)layout_size,
                         NULL, 0, &bytes, NULL)) {
        log_err(L"IOCTL_DISK_SET_DRIVE_LAYOUT_EX failed: %lu", GetLastError());
        free(layout);
        return FALSE;
    }
    free(layout);

    /* DELIBERATELY no IOCTL_DISK_UPDATE_PROPERTIES here — deferred to the
       caller after ext4 writes complete. See header comment above. */

    out_layout->esp_offset  = esp_start_lba  * SECTOR_BYTES;
    out_layout->esp_length  = (esp_end_lba  - esp_start_lba  + 1) * SECTOR_BYTES;
    out_layout->root_offset = root_start_lba * SECTOR_BYTES;
    out_layout->root_length = (root_end_lba - root_start_lba + 1) * SECTOR_BYTES;
    return TRUE;
}

enum { EFI_MODULES, EFI_GRUB, EFI_SHIM, EFI_PACKAGE_COUNT };

static const struct {
    const char *pool, *prefix, *root_directory;
    const wchar_t *workspace_name;
} efi_packages[EFI_PACKAGE_COUNT] = {
    { UBUNTU_GRUB_UNSIGNED_POOL, "grub-efi-" IP_DEB_ARCH_A "-bin_",
      "/usr/lib/grub/" IP_GRUB_PLATFORM_A, L"modules" },
    { "pool/main/g/grub2-signed", "grub-efi-" IP_DEB_ARCH_A "-signed_",
      "/usr/lib/grub/" IP_GRUB_PLATFORM_A "-signed", L"grub" },
    { "pool/main/s/shim-signed", "shim-signed_", "/usr/lib/shim", L"shim" },
};

static int prepare_efi_packages(const wchar_t *iso, const wchar_t *workspace,
                                wchar_t directories[EFI_PACKAGE_COUNT][MAX_PATH])
{
    for (int i = 0; i < EFI_PACKAGE_COUNT; ++i) {
        if (swprintf_s(directories[i], MAX_PATH, L"%ls\\%ls",
                       workspace, efi_packages[i].workspace_name) < 0) return -1;
        if (ubuntu_extract_deb(iso, efi_packages[i].pool, efi_packages[i].prefix,
                               directories[i], ubuntu_windows_tar) != 0) {
            if (i != EFI_MODULES) return -1;
            directories[i][0] = 0;
        }
    }
    return 0;
}

static int install_signed_efi(const wchar_t directories[EFI_PACKAGE_COUNT][MAX_PATH],
                              const wchar_t *esp)
{
    wchar_t boot[MAX_PATH], vendor[MAX_PATH];
    if (swprintf_s(boot, MAX_PATH, L"%lsEFI\\BOOT", esp) < 0 ||
        swprintf_s(vendor, MAX_PATH, L"%lsEFI\\ubuntu", esp) < 0) return -1;
    const wchar_t *destinations[] = {boot, vendor};
    const struct { int package; const wchar_t *member, *boot_name, *vendor_name; } files[] = {
        { EFI_GRUB, L"usr\\lib\\grub\\" IP_GRUB_PLATFORM L"-signed\\grub" IP_EFI_SFX L".efi.signed",
          L"grub" IP_EFI_SFX L".efi", L"grub" IP_EFI_SFX L".efi" },
        { EFI_SHIM, L"usr\\lib\\shim\\shim" IP_EFI_SFX L".efi.signed.latest",
          L"BOOT" IP_EFI_SFX_UP L".EFI", L"shim" IP_EFI_SFX L".efi" },
        { EFI_SHIM, L"usr\\lib\\shim\\mm" IP_EFI_SFX L".efi",
          L"mm" IP_EFI_SFX L".efi", L"mm" IP_EFI_SFX L".efi" },
    };
    wchar_t parent[MAX_PATH];
    if (swprintf_s(parent, MAX_PATH, L"%lsEFI", esp) < 0) return -1;
    if (!CreateDirectoryW(parent, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;
    for (size_t i = 0; i < ARRAYSIZE(destinations); ++i)
        if (!CreateDirectoryW(destinations[i], NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;

    for (size_t i = 0; i < ARRAYSIZE(files); ++i) {
        wchar_t source[MAX_PATH];
        if (swprintf_s(source, MAX_PATH, L"%ls\\%ls",
                       directories[files[i].package], files[i].member) < 0) return -1;
        const wchar_t *names[] = {files[i].boot_name, files[i].vendor_name};
        for (size_t j = 0; j < ARRAYSIZE(names); ++j) {
            wchar_t target[MAX_PATH];
            if (swprintf_s(target, MAX_PATH, L"%ls\\%ls", destinations[j], names[j]) < 0) return -1;
            if (!CopyFileW(source, target, FALSE)) {
                log_err(L"CopyFileW failed: %lu (%s -> %s)", GetLastError(), source, target);
                return -1;
            }
        }
    }
    return 0;
}

static int write_redirect_grub_cfg(const wchar_t *esp_dir, const char *root_uuid)
{
    char cfg[1024];
    int length = ubuntu_efi_redirect(root_uuid, cfg, sizeof(cfg));
    if (length < 0) return -1;

    wchar_t paths[2][MAX_PATH];
    swprintf(paths[0], MAX_PATH, L"%s%hs", esp_dir, UBUNTU_EFI_VENDOR UBUNTU_EFI_CONFIG);
    swprintf(paths[1], MAX_PATH, L"%s%hs", esp_dir, UBUNTU_EFI_BOOT UBUNTU_EFI_CONFIG);
    for (int i = 0; i < 2; i++) {
        HANDLE h = CreateFileW(paths[i], GENERIC_WRITE, 0, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            log_err(L"CreateFileW grub.cfg failed: %lu (%s)",
                    GetLastError(), paths[i]);
            return -1;
        }
        DWORD wr = 0;
        BOOL ok = WriteFile(h, cfg, (DWORD)length, &wr, NULL);
        CloseHandle(h);
        if (!ok || wr != (DWORD)length) return -1;
    }
    return 0;
}

static void stage_grub_modules(const wchar_t directories[EFI_PACKAGE_COUNT][MAX_PATH], ext4_writer_t *ew)
{
    for (int i = 0; i < EFI_PACKAGE_COUNT; ++i) {
        if (!directories[i][0]) continue;
        wchar_t src_dir[MAX_PATH], glob[MAX_PATH];
        if (swprintf_s(src_dir, MAX_PATH, L"%ls%hs", directories[i], efi_packages[i].root_directory) < 0) continue;
        for (wchar_t *p = src_dir; *p; ++p) if (*p == L'/') *p = L'\\';
        if (swprintf_s(glob, MAX_PATH, L"%ls\\*", src_dir) < 0) continue;
        WIN32_FIND_DATAW entry;
        HANDLE find = FindFirstFileW(glob, &entry);
        if (find == INVALID_HANDLE_VALUE) continue;
        int count = 0;
        do {
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            wchar_t source[MAX_PATH];
            char name[MAX_PATH * 3], target[1024];
            if (swprintf_s(source, MAX_PATH, L"%ls\\%ls", src_dir, entry.cFileName) < 0 ||
                !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.cFileName, -1,
                                     name, sizeof(name), NULL, NULL)) continue;
            int n = snprintf(target, sizeof(target), "%s/%s", efi_packages[i].root_directory, name);
            if (n >= 0 && n < sizeof(target) && ubuntu_stage_file(ew, source, target, NULL) == 0) ++count;
        } while (FindNextFileW(find, &entry));
        FindClose(find);
        log_msg(L"staged %d files from %hs", count, efi_packages[i].prefix);
    }
}

static void ubuntu_vhdx_progress(int percent, const char *message)
{
    wchar_t step[128];
    if (MultiByteToWideChar(CP_UTF8, 0, message, -1, step, ARRAYSIZE(step)))
        log_progress(percent, step);
}

static HANDLE open_ubuntu_iso(const wchar_t *iso_path, wchar_t *drive, ubuntu_media_t *media)
{
    HANDLE iso_handle = INVALID_HANDLE_VALUE;
    wchar_t iso_drive = 0;
    DWORD result;
    log_msg(L"Mounting ISO...");
    {
        VIRTUAL_STORAGE_TYPE st;
        OPEN_VIRTUAL_DISK_PARAMETERS op;
        ZeroMemory(&st, sizeof(st));
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_ISO;
        ZeroMemory(&op, sizeof(op));
        op.Version = OPEN_VIRTUAL_DISK_VERSION_1;

        DWORD cdrom_before = u_snapshot_cdrom_drives();
        result = OpenVirtualDisk(&st, iso_path,
                                 VIRTUAL_DISK_ACCESS_READ,
                                 OPEN_VIRTUAL_DISK_FLAG_NONE,
                                 &op, &iso_handle);
        if (result != ERROR_SUCCESS) {
            log_err(L"OpenVirtualDisk(ISO) failed (%lu)", result);
            return INVALID_HANDLE_VALUE;
        }
        result = AttachVirtualDisk(iso_handle, NULL,
                                   ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY,
                                   0, NULL, NULL);
        if (result != ERROR_SUCCESS) {
            log_err(L"AttachVirtualDisk(ISO) failed (%lu)", result);
            CloseHandle(iso_handle);
            return INVALID_HANDLE_VALUE;
        }
        for (int i = 0; i < 20; i++) {
            DWORD now = u_snapshot_cdrom_drives();
            DWORD newly = now & ~cdrom_before;
            if (newly) {
                for (int b = 0; b < 26; b++) {
                    if (newly & (1u << b)) { iso_drive = (wchar_t)(L'A' + b); break; }
                }
                break;
            }
            Sleep(500);
        }
        if (!iso_drive) {
            log_err(L"ISO mounted but no drive letter appeared");
            goto cleanup;
        }
    }
    {
        wchar_t root[4]; swprintf(root, 4, L"%c:\\", iso_drive);
        wchar_t label[64];
        int ready = 0;
        for (int i = 0; i < 30; i++) {
            if (GetVolumeInformationW(root, label, 64, NULL, NULL, NULL, NULL, 0)) {
                ready = 1; break;
            }
            Sleep(500);
        }
        if (!ready) {
            log_err(L"ISO volume never became accessible");
            goto cleanup;
        }
    }
    const wchar_t root[] = { iso_drive, L':', L'\0' };
    const char *error;
    if (ubuntu_media_open(root, IP_DEB_ARCH_A, media, &error) != 0) {
        log_err(L"%hs", error);
        goto cleanup;
    }
    log_msg(L"Ubuntu media: %hs %s, kernel %hs",
            UBUNTU_CODENAME, IP_DEB_ARCH, media->kernel_version);
    *drive = iso_drive;
    return iso_handle;

cleanup:
    DetachVirtualDisk(iso_handle, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    CloseHandle(iso_handle);
    return INVALID_HANDLE_VALUE;
}

int prefetch_ubuntu_iso_build_deps(const wchar_t *iso_path,
                                  const wchar_t *out_dir, const wchar_t *mirror)
{
    wchar_t cached[MAX_PATH];
    char resolved[MAX_PATH * 4] = {0};
    if (!iso_path[0]) {
        wchar_t cache[MAX_PATH], temp[MAX_PATH];
        log_progress(0, L"Checking image");
        if (image_cache_dir(cache) || ubuntu_archive_temp_dir(temp)) {
            log_err(L"Could not prepare the Ubuntu image cache.");
            return 1;
        }
        int error = ubuntu_fetch_iso(cache, temp, cached);
        ubuntu_archive_remove_tree(temp);
        if (error || !WideCharToMultiByte(CP_UTF8, 0, cached, -1, resolved, sizeof resolved, NULL, NULL)) {
            image_download_error(error, "Ubuntu Desktop");
            return 1;
        }
        iso_path = cached;
        log_progress(0, L"Preparing Ubuntu disk");
    }
    ubuntu_media_t media;
    wchar_t iso_drive;
    HANDLE iso = open_ubuntu_iso(iso_path, &iso_drive, &media);
    if (iso == INVALID_HANDLE_VALUE) return 1;

    wchar_t kernel[UBUNTU_KERNEL_VERSION_SIZE];
    int result = 1;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, media.kernel_version,
                            -1, kernel, ARRAYSIZE(kernel)) != 0) {
        const wchar_t root[] = { iso_drive, L':', L'\0' };
        result = do_prefetch_build_deps(L"resolute", kernel, out_dir, mirror, root, &media);
    }

    sqfs_close(media.rootfs);
    DetachVirtualDisk(iso, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    CloseHandle(iso);
    if (!result && resolved[0]) printf("DONE:%s\n", resolved);
    else if (!result) log_done(out_dir);
    return result;
}

int do_ubuntu_to_vhdx(const wchar_t *iso_path_arg,
                      const wchar_t *vhdx_path_arg,
                      int size_gb,
                      const wchar_t *manifest_path, const wchar_t *extras)
{
    int exit_code = 1;
    DWORD result;
    wchar_t iso_path[MAX_PATH];
    wchar_t vhdx_path[MAX_PATH];

    HANDLE iso_handle = INVALID_HANDLE_VALUE;
    wchar_t iso_drive = 0;
    ubuntu_media_t media = {0};
    BOOL vhdx_created = FALSE;

    HANDLE vhdx_handle = INVALID_HANDLE_VALUE;
    HANDLE disk_handle = INVALID_HANDLE_VALUE;
    wchar_t phys_path[MAX_PATH];
    DWORD disk_number = 0;

    wchar_t esp_mount[MAX_PATH] = { 0 };
    BOOL esp_mounted = FALSE;
    wchar_t efi_workspace[MAX_PATH] = { 0 }, packages[EFI_PACKAGE_COUNT][MAX_PATH];

    if (size_gb < 16) size_gb = 16;
    uint64_t total_bytes = (uint64_t)size_gb * 1024ULL * 1024ULL * 1024ULL;

    DWORD path_length = GetFullPathNameW(iso_path_arg, MAX_PATH, iso_path, NULL);
    if (!path_length || path_length >= MAX_PATH) {
        log_err(L"Invalid ISO path: %s", iso_path_arg);
        return 1;
    }
    if (GetFileAttributesW(iso_path) == INVALID_FILE_ATTRIBUTES) {
        log_err(L"ISO not found: %s", iso_path);
        return 1;
    }
    path_length = GetFullPathNameW(vhdx_path_arg, MAX_PATH, vhdx_path, NULL);
    if (!path_length || path_length >= MAX_PATH) {
        log_err(L"Invalid VHDX path: %s", vhdx_path_arg);
        return 1;
    }
    if (_wcsicmp(iso_path, vhdx_path) == 0) {
        log_err(L"The input ISO and output VHDX must be different files");
        return 1;
    }

    if (extras && (!manifest_path || ubuntu_stage_manifest(NULL, manifest_path, 1, NULL) != 0)) {
        log_err(L"Invalid Ubuntu provisioning manifest");
        return 1;
    }
    log_progress(2, L"Inspecting Ubuntu ISO");
    iso_handle = open_ubuntu_iso(iso_path, &iso_drive, &media);
    if (iso_handle == INVALID_HANDLE_VALUE) goto cleanup;
    const wchar_t iso_root[] = { iso_drive, L':', L'\0' };
    if (ubuntu_archive_temp_dir(efi_workspace) != 0) {
        efi_workspace[0] = 0;
        log_err(L"Could not create an Ubuntu EFI package workspace");
        goto cleanup;
    }
    if (prepare_efi_packages(iso_root, efi_workspace, packages) != 0) goto cleanup;
    if (!DeleteFileW(vhdx_path) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        log_err(L"Could not replace output VHDX: %s", vhdx_path);
        goto cleanup;
    }

    /* ---- Step 3: Create + attach the VHDX (fixed allocation). ---- */
    log_msg(L"Creating %d GiB VHDX...", size_gb);
    log_progress(4, L"Creating VHDX");
    {
        VIRTUAL_STORAGE_TYPE st;
        CREATE_VIRTUAL_DISK_PARAMETERS params;
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
        st.VendorId = VHDX_VENDOR_MS_LOCAL;
        ZeroMemory(&params, sizeof(params));
        params.Version = CREATE_VIRTUAL_DISK_VERSION_2;
        params.Version2.MaximumSize = total_bytes;
        params.Version2.BlockSizeInBytes = 1024 * 1024;
        params.Version2.SectorSizeInBytes = 512;
        params.Version2.PhysicalSectorSizeInBytes = 4096;
        /* Dynamic VHDX: file grows on demand, matches the Windows
           --to-vhdx path. An earlier revision used fixed allocation but
           with the GPT/UPDATE_PROPERTIES bug fixed, dynamic works for
           Linux too and saves the upfront 40 GB zeroing. */
        result = CreateVirtualDisk(&st, vhdx_path,
                                   VIRTUAL_DISK_ACCESS_NONE,
                                   NULL,
                                   CREATE_VIRTUAL_DISK_FLAG_NONE,
                                   0, &params, NULL, &vhdx_handle);
        if (result != ERROR_SUCCESS) {
            log_err(L"CreateVirtualDisk failed (%lu)", result);
            goto cleanup;
        }
        vhdx_created = TRUE;
    }
    {
        ATTACH_VIRTUAL_DISK_PARAMETERS ap;
        ZeroMemory(&ap, sizeof(ap));
        ap.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
        /* BYPASS_DEFAULT_ENCRYPTION_POLICY: prevents the new VHDX from
           auto-inheriting BitLocker encryption on host volumes that have
           default-encrypt enabled, which would block UEFI from reading
           our boot sectors.  */
        result = AttachVirtualDisk(vhdx_handle, NULL,
                                   ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER |
                                   ATTACH_VIRTUAL_DISK_FLAG_BYPASS_DEFAULT_ENCRYPTION_POLICY,
                                   0, &ap, NULL);
        if (result != ERROR_SUCCESS) {
            log_err(L"AttachVirtualDisk(VHDX) failed (%lu)", result);
            goto cleanup;
        }
    }
    {
        DWORD plen = sizeof(phys_path);
        result = GetVirtualDiskPhysicalPath(vhdx_handle, &plen, phys_path);
        if (result != ERROR_SUCCESS) {
            log_err(L"GetVirtualDiskPhysicalPath failed (%lu)", result);
            goto cleanup;
        }
        disk_number = u_get_disk_number_from_path(phys_path);
    }
    /* FILE_FLAG_NO_BUFFERING + FILE_FLAG_WRITE_THROUGH: mandatory for fast
       writes through \\.\PhysicalDriveN. Without these,
       writes go through NTFS cache - 10-30 MB/s throughput AND ordering
       issues. NO_BUFFERING requires sector-aligned offsets/lengths/buffers,
       which the ext4 writer already guarantees. */
    disk_handle = CreateFileW(phys_path, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING,
                              FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
                              NULL);
    if (disk_handle == INVALID_HANDLE_VALUE) {
        log_err(L"Open physical disk failed: %lu", GetLastError());
        goto cleanup;
    }

    /* ---- Step 4: Partition (ESP + Linux root). ---- */
    log_msg(L"Partitioning (GPT: ESP %llu MiB + Linux root)...",
            (unsigned long long)(ESP_SIZE_BYTES / (1024 * 1024)));
    log_progress(6, L"Partitioning");
    linux_gpt_layout_t layout = { 0 };
    if (!apply_linux_gpt_layout(disk_handle, total_bytes, ESP_SIZE_BYTES, &layout)) {
        goto cleanup;
    }
    Sleep(250);  /* let Windows settle */

    /* ---- Step 5: Open ext4 writer, ingest squashfs into root. ---- */
    log_msg(L"Building ext4 + ingesting squashfs...");
    log_progress(10, L"Building ext4 root");
    uint64_t root_lba_start = layout.root_offset / 512ULL;
    uint64_t root_lba_count = layout.root_length / 512ULL;

    uint64_t inode_count = (uint64_t)sqfs_sb(media.rootfs)->inode_count * 2 + 4096;
    if (inode_count > UINT32_MAX) {
        log_err(L"Ubuntu image requires too many filesystem inodes");
        goto cleanup;
    }
    uint32_t est_inodes = (uint32_t)inode_count;

    ext4_writer_t *ew = ext4_writer_open(disk_handle,
                                          root_lba_start, root_lba_count,
                                          est_inodes);
    if (!ew) {
        log_err(L"ext4_writer_open failed");
        goto cleanup;
    }
    ext4_writer_set_label(ew, UBUNTU_ROOT_LABEL);
    char uuid_text[40];
    ext4_writer_get_uuid_text(ew, uuid_text, sizeof(uuid_text));
    log_msg(L"root UUID: %hs", uuid_text);

    if (ubuntu_ingest_rootfs(ew, media.rootfs, ubuntu_vhdx_progress) != 0) {
        log_err(L"SquashFS root filesystem ingest failed");
        ext4_writer_close(ew);
        goto cleanup;
    }

    /* ---- Step 7: Stage grub modules + shim binaries from .debs. ---- */
    log_msg(L"Installing grub modules + shim from ISO .debs...");
    /* "Building" — not "Staging". This is part of the vanilla Ubuntu
       install; the AppSandbox-extras staging phase is later (Step 10). */
    log_progress(78, L"Installing grub modules");
    stage_grub_modules(packages, ew);

    /* ---- Step 7b: Stage the ISO's pool/main + dists/ into rootfs so
       first-boot apt operations (dkms + build-essential +
       linux-headers-$(uname -r)) work offline without needing internet
       or a fresh apt update against archive.ubuntu.com. ~296 MiB. ---- */
    log_msg(L"Staging ISO pool/main + dists/ as a local apt source...");
    log_progress(80, L"Building local apt mirror");
    if (ubuntu_stage_iso_apt(ew, iso_root, NULL) != 0) {
        log_err(L"Could not stage the Ubuntu ISO package repository");
        ext4_writer_close(ew);
        goto cleanup;
    }

    if (ubuntu_write_boot_config(ew, media.kernel_version, 0) != 0 ||
        ubuntu_install_firstboot(ew, 0) != 0) {
        log_err(L"Could not write Ubuntu boot and provisioning files");
        ext4_writer_close(ew);
        goto cleanup;
    }

    /* ---- Step 10: Honour --stage MANIFEST for caller-supplied files.
       This is the only true "Staging" phase — it copies AppSandbox's own
       resource files (agent ELFs, kernel modules, systemd units, etc.)
       into the rootfs. Everything before this point is the vanilla
       Ubuntu install (reports as "Building" / "Installing"). ---- */
    if (extras && ubuntu_stage_tree(ew, extras, "/opt/appsandbox", NULL) != 0) {
        log_err(L"Could not stage the Ubuntu extras directory");
        ext4_writer_close(ew);
        goto cleanup;
    }
    if (manifest_path) {
        log_msg(L"Staging AppSandbox extras from manifest...");
        log_progress(85, L"Staging AppSandbox extras");
        if (ubuntu_stage_manifest(ew, manifest_path, extras != NULL, NULL) != 0) {
            log_err(L"Could not stage the Ubuntu provisioning manifest");
            ext4_writer_close(ew);
            goto cleanup;
        }
    }

    /* ---- Close ext4 writer (flushes everything to disk). ---- */
    log_progress(88, L"Finalising ext4");
    if (ext4_writer_close(ew) != 0) {
        log_err(L"ext4_writer_close failed");
        goto cleanup;
    }

    /* ---- Step 11: Re-scan volumes so ESP appears. ---- */
    {
        DWORD bytes;
        DeviceIoControl(disk_handle, IOCTL_DISK_UPDATE_PROPERTIES,
                        NULL, 0, NULL, 0, &bytes, NULL);
    }
    CloseHandle(disk_handle);
    disk_handle = INVALID_HANDLE_VALUE;
    Sleep(1500);  /* let volume manager publish */

    /* ---- Step 12: Mount + format ESP, install signed shim/grub. ---- */
    log_msg(L"Mounting + formatting ESP...");
    log_progress(92, L"ESP setup");
    {
        wchar_t esp_vol[MAX_PATH];
        if (!u_find_partition_volume(disk_number, layout.esp_offset,
                                     esp_vol, MAX_PATH)) {
            log_err(L"Could not find ESP volume");
            goto cleanup;
        }
        if (!u_create_temp_mount_dir(L"asb_uvhdx_esp", esp_mount, MAX_PATH)) {
            log_err(L"create_temp_mount_dir failed");
            goto cleanup;
        }
        if (!u_mount_volume_to_dir(esp_vol, esp_mount)) {
            log_err(L"mount ESP failed: %lu", GetLastError());
            goto cleanup;
        }
        esp_mounted = TRUE;
    }
    if (!u_format_fat32(esp_mount, L"ESP")) {
        log_err(L"format ESP failed");
        goto cleanup;
    }

    log_msg(L"Installing signed shim + grub from ISO .debs...");
    log_progress(95, L"Installing boot loader");
    if (install_signed_efi(packages, esp_mount) != 0) {
        log_err(L"Could not install Ubuntu EFI boot files");
        goto cleanup;
    }
    if (write_redirect_grub_cfg(esp_mount, uuid_text) != 0) goto cleanup;

    log_progress(99, L"Done");
    log_done(vhdx_path);
    exit_code = 0;

cleanup:
    sqfs_close(media.rootfs);
    if (efi_workspace[0]) ubuntu_archive_remove_tree(efi_workspace);
    if (esp_mounted) {
        u_unmount_volume_from_dir(esp_mount);
        RemoveDirectoryW(esp_mount);
    }
    if (disk_handle != INVALID_HANDLE_VALUE) CloseHandle(disk_handle);
    if (vhdx_handle != INVALID_HANDLE_VALUE) {
        DetachVirtualDisk(vhdx_handle, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
        CloseHandle(vhdx_handle);
    }
    if (iso_handle != INVALID_HANDLE_VALUE) {
        DetachVirtualDisk(iso_handle, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
        CloseHandle(iso_handle);
    }
    if (exit_code != 0 && vhdx_created) DeleteFileW(vhdx_path);
    return exit_code;
}
