#ifndef _WIN32
#define __STDC_WANT_LIB_EXT1__ 1
#endif
#include "linux_provision.h"

#include <ctype.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#define wipe SecureZeroMemory
#else
#include <CommonCrypto/CommonDigest.h>
#define wipe(buffer, size) memset_s(buffer, size, 0, size)
#endif

#define SHA512_DIGEST_LEN 64

typedef struct {
    const void *data;
    size_t len;
} sha512_part_t;

static int sha512_parts(const sha512_part_t *parts, unsigned count, unsigned repetitions,
                        uint8_t out[SHA512_DIGEST_LEN])
{
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA512_ALGORITHM, NULL, 0) != 0)
        return 0;
    int ok = BCryptCreateHash(algorithm, &hash, NULL, 0, NULL, 0, 0) == 0;
    for (unsigned i = 0; i < repetitions && ok; ++i)
        for (unsigned j = 0; j < count && ok; ++j)
            if (parts[j].len)
                ok = BCryptHashData(hash, (PUCHAR)parts[j].data, (ULONG)parts[j].len, 0) == 0;
    if (ok) ok = BCryptFinishHash(hash, out, SHA512_DIGEST_LEN, 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
#else
    CC_SHA512_CTX context;
    CC_SHA512_Init(&context);
    for (unsigned i = 0; i < repetitions; ++i)
        for (unsigned j = 0; j < count; ++j)
            if (parts[j].len)
                CC_SHA512_Update(&context, parts[j].data, (CC_LONG)parts[j].len);
    CC_SHA512_Final(out, &context);
    wipe(&context, sizeof(context));
    return 1;
#endif
}

static int sha512_oneshot(const sha512_part_t *parts, int count, uint8_t out[SHA512_DIGEST_LEN])
{
    return sha512_parts(parts, (unsigned)count, 1, out);
}

static int sha512_repeat(const void *data, size_t length, unsigned count, uint8_t out[SHA512_DIGEST_LEN])
{
    const sha512_part_t part = { data, length };
    return sha512_parts(&part, 1, count, out);
}

static const char crypt_b64[] =
    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

/* Encode three bytes as four crypt-b64 chars, in the specific order Drepper
   defined. n = number of chars to emit (1..4). */
static void crypt_b64_3(unsigned b2, unsigned b1, unsigned b0, int n, char **out)
{
    unsigned w = (b2 << 16) | (b1 << 8) | b0;
    while (n-- > 0) {
        *(*out)++ = crypt_b64[w & 0x3f];
        w >>= 6;
    }
}

/* Drepper SHA-512 crypt. `key` is the password bytes; `salt` is up to 16
   bytes from the crypt_b64 alphabet. Writes the encoded result (including
   the "$6$<salt>$" prefix) into `out`. `out_size` must be >= 110.
   Returns the number of chars written (not including NUL), or 0 on error. */
static int sha512_crypt(const char *key, size_t key_len,
                         const char *salt, size_t salt_len,
                         char *out, size_t out_size)
{
    /* Algorithm uses two "rolling" SHA-512 inputs: digest A (the per-round
       hash) and digest B (a key-derived seed used to padding-extend A). */
    uint8_t alt[SHA512_DIGEST_LEN];   /* digest B (intermediate) */
    uint8_t digest[SHA512_DIGEST_LEN]; /* digest A / running hash C */
    uint8_t p_seq[SHA512_DIGEST_LEN]; /* DP digest, expanded to P below */
    uint8_t s_seq[SHA512_DIGEST_LEN]; /* DS digest, expanded to S below */
    uint8_t *P = NULL, *S = NULL;
    int rc = 0;
    size_t cnt;
    int rounds = 5000;  /* default rounds for $6$ */
    char *cp;
    int i;

    sha512_part_t parts[64];
    int n;

    if (key_len > 256 || salt_len > 16 || out_size < 110)
        return 0;

    /* --- Step 4-8: compute digest B = SHA512(key || salt || key) --- */
    n = 0;
    parts[n].data = key;  parts[n].len = key_len; n++;
    parts[n].data = salt; parts[n].len = salt_len; n++;
    parts[n].data = key;  parts[n].len = key_len; n++;
    if (!sha512_oneshot(parts, n, alt)) goto cleanup;

    /* --- Step 1-3, 9-12: digest A = SHA512(key, salt, then key-len bytes
       from alt (full 64-byte blocks at a time), then key-bit-pattern feeds.) */
    n = 0;
    parts[n].data = key;  parts[n].len = key_len; n++;
    parts[n].data = salt; parts[n].len = salt_len; n++;

    /* Feed full 64-byte blocks of alt for each 64-byte chunk of key length */
    cnt = key_len;
    while (cnt > SHA512_DIGEST_LEN) {
        parts[n].data = alt; parts[n].len = SHA512_DIGEST_LEN; n++;
        cnt -= SHA512_DIGEST_LEN;
    }
    if (cnt > 0) {
        parts[n].data = alt; parts[n].len = cnt; n++;
    }

    /* For each bit of key_len (low bit first), alternately feed alt or key */
    for (cnt = key_len; cnt > 0; cnt >>= 1) {
        if (cnt & 1) {
            parts[n].data = alt; parts[n].len = SHA512_DIGEST_LEN; n++;
        } else {
            parts[n].data = key; parts[n].len = key_len; n++;
        }
    }

    if (!sha512_oneshot(parts, n, digest)) goto cleanup;

    /* --- Steps 13-15: DP = SHA512(key repeated key_len times). Number of
       feeds equals key length, which can be larger than parts[]. Use
       incremental hashing so we don't care about parts[] capacity here. */
    if (!sha512_repeat(key, key_len, (unsigned)key_len, p_seq)) goto cleanup;

    /* Expand DP into P: floor(key_len / 64) full copies + (key_len % 64) bytes */
    P = (uint8_t *)malloc(key_len > 0 ? key_len : 1);
    if (!P) goto cleanup;
    {
        size_t left = key_len;
        uint8_t *dst = P;
        while (left >= SHA512_DIGEST_LEN) {
            memcpy(dst, p_seq, SHA512_DIGEST_LEN);
            dst += SHA512_DIGEST_LEN;
            left -= SHA512_DIGEST_LEN;
        }
        if (left) memcpy(dst, p_seq, left);
    }

    /* --- Steps 16-18: DS = SHA512(salt repeated (16 + digest[0]) times).
       digest[0] is 0..255 so reps can be up to 271 — way past parts[]
       capacity, so incremental again. */
    if (!sha512_repeat(salt, salt_len, 16u + digest[0], s_seq)) goto cleanup;

    /* Expand DS into S */
    S = (uint8_t *)malloc(salt_len > 0 ? salt_len : 1);
    if (!S) goto cleanup;
    {
        size_t left = salt_len;
        uint8_t *dst = S;
        while (left >= SHA512_DIGEST_LEN) {
            memcpy(dst, s_seq, SHA512_DIGEST_LEN);
            dst += SHA512_DIGEST_LEN;
            left -= SHA512_DIGEST_LEN;
        }
        if (left) memcpy(dst, s_seq, left);
    }

    /* --- Step 21: main loop, 5000 rounds. Each round hashes a sequence of
       (P, S, prev_digest) chosen by the round index parity vs 2/3/7. */
    for (i = 0; i < rounds; i++) {
        n = 0;
        if (i & 1) { parts[n].data = P; parts[n].len = key_len; n++; }
        else       { parts[n].data = digest; parts[n].len = SHA512_DIGEST_LEN; n++; }
        if (i % 3) { parts[n].data = S; parts[n].len = salt_len; n++; }
        if (i % 7) { parts[n].data = P; parts[n].len = key_len; n++; }
        if (i & 1) { parts[n].data = digest; parts[n].len = SHA512_DIGEST_LEN; n++; }
        else       { parts[n].data = P; parts[n].len = key_len; n++; }
        if (!sha512_oneshot(parts, n, digest)) goto cleanup;
    }

    /* --- Step 22: encode digest into crypt_b64 form, in a specific 21-group
       permutation defined by the spec. Final char encodes the leftover byte. */
    cp = out;
    memcpy(cp, "$6$", 3);
    cp += 3;
    if (salt_len > 0) {
        memcpy(cp, salt, salt_len);
        cp += salt_len;
    }
    *cp++ = '$';

    crypt_b64_3(digest[ 0], digest[21], digest[42], 4, &cp);
    crypt_b64_3(digest[22], digest[43], digest[ 1], 4, &cp);
    crypt_b64_3(digest[44], digest[ 2], digest[23], 4, &cp);
    crypt_b64_3(digest[ 3], digest[24], digest[45], 4, &cp);
    crypt_b64_3(digest[25], digest[46], digest[ 4], 4, &cp);
    crypt_b64_3(digest[47], digest[ 5], digest[26], 4, &cp);
    crypt_b64_3(digest[ 6], digest[27], digest[48], 4, &cp);
    crypt_b64_3(digest[28], digest[49], digest[ 7], 4, &cp);
    crypt_b64_3(digest[50], digest[ 8], digest[29], 4, &cp);
    crypt_b64_3(digest[ 9], digest[30], digest[51], 4, &cp);
    crypt_b64_3(digest[31], digest[52], digest[10], 4, &cp);
    crypt_b64_3(digest[53], digest[11], digest[32], 4, &cp);
    crypt_b64_3(digest[12], digest[33], digest[54], 4, &cp);
    crypt_b64_3(digest[34], digest[55], digest[13], 4, &cp);
    crypt_b64_3(digest[56], digest[14], digest[35], 4, &cp);
    crypt_b64_3(digest[15], digest[36], digest[57], 4, &cp);
    crypt_b64_3(digest[37], digest[58], digest[16], 4, &cp);
    crypt_b64_3(digest[59], digest[17], digest[38], 4, &cp);
    crypt_b64_3(digest[18], digest[39], digest[60], 4, &cp);
    crypt_b64_3(digest[40], digest[61], digest[19], 4, &cp);
    crypt_b64_3(digest[62], digest[20], digest[41], 4, &cp);
    crypt_b64_3(       0,         0, digest[63], 2, &cp);

    *cp = '\0';
    rc = (int)(cp - out);

cleanup:
    if (P) { wipe(P, key_len); free(P); }
    if (S) { wipe(S, salt_len); free(S); }
    wipe(digest, sizeof(digest));
    wipe(alt, sizeof(alt));
    wipe(p_seq, sizeof(p_seq));
    wipe(s_seq, sizeof(s_seq));
    return rc;
}

int asb_linux_password_hash(const char *utf8, size_t length, char *out, size_t capacity)
{
    if (!utf8 || !out || length > 256 || capacity < 110) return 0;
    uint8_t entropy[16];
    char salt[sizeof(entropy)];
#ifdef _WIN32
    if (BCryptGenRandom(NULL, entropy, sizeof(entropy), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return 0;
#else
    arc4random_buf(entropy, sizeof(entropy));
#endif
    for (size_t i = 0; i < sizeof(salt); ++i)
        salt[i] = crypt_b64[entropy[i] & 0x3f];
    int result = sha512_crypt(utf8, length, salt, sizeof(salt), out, capacity);
    wipe(entropy, sizeof(entropy));
    return result;
}

const wchar_t *asb_linux_validate_username(const wchar_t *username, size_t length, int omarchy)
{
    if (!length) return L"Username is required.";
    /* Canonical Subiquity 26.04 reserved-usernames. */
    static const wchar_t *reserved[] = {
        L"root", L"daemon", L"bin", L"sys", L"sync", L"games", L"man", L"lp",
        L"mail", L"news", L"uucp", L"proxy", L"www-data", L"backup", L"list",
        L"irc", L"gnats", L"nobody", L"adm", L"tty", L"disk", L"kmem", L"dialout",
        L"fax", L"voice", L"cdrom", L"floppy", L"tape", L"sudo", L"audio", L"dip",
        L"operator", L"src", L"shadow", L"utmp", L"video", L"sasl", L"plugdev",
        L"staff", L"users", L"nogroup", L"netplan", L"ftn", L"mysql", L"tac-plus",
        L"alias", L"qmail", L"qmaild", L"qmails", L"qmailr", L"qmailq", L"qmaill",
        L"qmailp", L"asterisk", L"vpopmail", L"vchkpw", L"slurm", L"hacluster",
        L"haclient", L"grsec-tpe", L"grsec-sock-all", L"grsec-sock-clt",
        L"grsec-sock-srv", L"grsec-proc", L"ceph", L"opensrf", L"libvirt-qemu",
        L"admin", L"Debian-exim", L"bind", L"crontab", L"cupsys", L"dcc", L"dhcp",
        L"dictd", L"dnsmasq", L"dovecot", L"fetchmail", L"firebird", L"ftp", L"fuse",
        L"gdm", L"haldaemon", L"hplilp", L"identd", L"input", L"jwhois", L"klog",
        L"kvm", L"lpadmin", L"maas", L"messagebus", L"mythtv", L"netdev", L"powerdev",
        L"radvd", L"render", L"saned", L"sbuild", L"scanner", L"sgx", L"slocate",
        L"ssh", L"sshd", L"ssl-cert", L"sslwrap", L"statd", L"syslog", L"telnetd", L"tftpd"
    };
    static const wchar_t *arch_reserved[] = {
        L"_talkd", L"alpm", L"avahi", L"clock", L"cups", L"cups-browsed", L"dbus", L"docker",
        L"empower", L"git", L"greeter", L"http", L"i2c", L"locate", L"lock", L"log", L"mem",
        L"network", L"optical", L"pcscd", L"polkitd", L"power", L"proc", L"rfkill", L"rtkit",
        L"seat", L"smmsp", L"storage", L"systemd-coredump", L"systemd-imds", L"systemd-journal",
        L"systemd-journal-remote", L"systemd-network", L"systemd-oom", L"systemd-resolve",
        L"systemd-timesync", L"tss", L"uuidd", L"wheel", L"qemu", L"brltty", L"gluster",
        L"rpc", L"nvidia-persistenced", L"sddm"
    };
    if (length > 32) return L"Username cannot exceed 32 characters (Linux limit).";
    for (size_t i = 0; i < length; i++) {
        wchar_t ch = username[i];
        if (!((ch >= L'a' && ch <= L'z') || ch == L'_' ||
              (i && ((ch >= L'0' && ch <= L'9') || ch == L'-'))))
            return L"Linux username: lowercase letters, digits, _ and - only; start with a letter or _.";
    }
    for (int group = 0; group < (omarchy ? 2 : 1); ++group) {
        const wchar_t *const *names = group ? arch_reserved : reserved;
        size_t count = (group ? sizeof(arch_reserved) : sizeof(reserved)) / sizeof(*names);
        for (size_t i = 0; i < count; i++)
            if (wcslen(names[i]) == length && wcsncmp(username, names[i], length) == 0)
                return L"Username is a reserved name.";
    }
    return NULL;
}


void asb_linux_locale_from_tag(const char *tag, char *out, size_t capacity)
{
    static const struct { const char *language, *region; } locales[] = {
        { "de", "DE" }, { "en", "US" }, { "es", "ES" }, { "fr", "FR" },
        { "it", "IT" }, { "pt", "PT" }, { "ru", "RU" }, { "zh", "CN" },
    };
    snprintf(out, capacity, "en_US.UTF-8");
    if (!tag || strcspn(tag, "-_") != 2) return;

    char language[] = { (char)tolower((unsigned char)tag[0]), (char)tolower((unsigned char)tag[1]), 0 };
    char script[5] = "", region[4] = "";
    for (const char *p = tag + 2; *p; ) {
        size_t length = strcspn(++p, "-_");
        if (length == 4) {
            for (size_t i = 0; i < length; ++i) script[i] = (char)tolower((unsigned char)p[i]);
        } else if (length == 2 || length == 3) {
            for (size_t i = 0; i < length; ++i) region[i] = (char)toupper((unsigned char)p[i]);
            region[length] = 0;
        }
        p += length;
    }
    for (size_t i = 0; i < sizeof(locales) / sizeof(locales[0]); ++i) {
        if (strcmp(language, locales[i].language) != 0) continue;
        const char *country = region[0] ? region : locales[i].region;
        if (strcmp(language, "zh") == 0) {
            if (!region[0] && strcmp(script, "hant") == 0) country = "TW";
            else if (strcmp(country, "TW") != 0 && strcmp(country, "HK") != 0 && strcmp(country, "SG") != 0)
                country = "CN";
        }
        snprintf(out, capacity, "%s_%s.UTF-8", language, country);
        return;
    }
}

const char *asb_linux_xkb_layout(uint32_t klid, const char **variant)
{
    static const struct { uint32_t klid; const char *layout, *variant; } variants[] = {
        { 0x00010409, "us", "dvorak" }, { 0x00020409, "us", "intl" },
        { 0x00030409, "us", "dvorak-l" }, { 0x00040409, "us", "dvorak-r" },
        { 0x00000452, "gb", "extd" }, { 0x0000100c, "ch", "fr" },
        { 0x00001009, "ca", "" }, { 0x00000c0c, "ca", "fr-legacy" },
        { 0x00011009, "ca", "multix" }, { 0x0001041f, "tr", "f" },
        { 0x00010419, "ru", "typewriter" }, { 0x00010405, "cz", "qwerty" },
        { 0x00010415, "pl", "qwertz" }, { 0x00010410, "it", "ibm" },
        { 0x00060409, "us", "colemak" }, { 0x00020401, "ara", "azerty" },
        { 0x00020407, "de", "e1" }, { 0x00030407, "de", "e2" },
        { 0x0001040c, "fr", "afnor" }, { 0x0002040c, "fr", "bepo_afnor" },
        { 0x00020402, "bg", "bas_phonetic" }, { 0x00040402, "bg", "phonetic" },
        { 0x00020422, "ua", "winkeysenhanced" }, { 0x0000081a, "rs", "latin" },
        { 0x00060408, "gr", "polytonic" }, { 0x0001040e, "hu", "qwerty" },
        { 0x00000418, "ro", "winkeys" }, { 0x00010418, "ro", "std" },
        { 0x00020419, "ru", "phonetic_winkeys" }, { 0x0001041b, "sk", "qwerty" },
        { 0x0001041e, "th", "pat" }, { 0x0003041e, "th", "pat" },
        { 0x00000420, "in", "urd-winkeys" }, { 0x00000427, "lt", "ibm" },
        { 0x00020427, "lt", "std" }, { 0x00000429, "ir", "winkeys" },
        { 0x0000042b, "am", "eastern" }, { 0x0001042b, "am", "western" },
        { 0x0002042b, "am", "phonetic" }, { 0x0000082c, "az", "cyrillic" },
        { 0x00020437, "ge", "ergonomic" }, { 0x00000445, "in", "ben" },
        { 0x00010445, "in", "ben_inscript" }, { 0x00020445, "in", "ben_inscript" },
        { 0x00000446, "in", "guru" }, { 0x00000447, "in", "guj" },
        { 0x00000448, "in", "ori" }, { 0x00000449, "in", "tam" },
        { 0x0000044a, "in", "tel" }, { 0x0000044b, "in", "kan" },
        { 0x0000044c, "in", "mal" }, { 0x0000044e, "in", "marathi" },
        { 0x00004009, "in", "eng" }, { 0x00010402, "us", "" },
        { 0x0002040d, "il", "si2" }, { 0x0003040d, "il", "si2" },
    };
    static const struct { uint16_t id; const char *xkb; } map[] = {
        { 0x0409, "us" }, { 0x0809, "gb" }, { 0x0c09, "us" }, /* en-AU->us */
        { 0x0407, "de" }, { 0x0c07, "at" }, { 0x0807, "ch" },
        { 0x040c, "fr" }, { 0x0c0c, "ca" }, { 0x080c, "be" }, { 0x100c, "ch" },
        { 0x0410, "it" }, { 0x0810, "ch" },
        { 0x040a, "es" }, { 0x080a, "latam" }, { 0x0c0a, "es" },
        { 0x0416, "br" }, { 0x0816, "pt" },
        { 0x0411, "jp" }, { 0x0412, "kr" },
        { 0x0804, "cn" }, { 0x0404, "tw" }, { 0x0c04, "cn" }, { 0x1404, "cn" },
        { 0x0419, "ru" }, { 0x0415, "pl" },
        { 0x0413, "nl" }, { 0x0813, "be" },
        { 0x041d, "se" }, { 0x0414, "no" }, { 0x0406, "dk" }, { 0x040b, "fi" },
        { 0x0405, "cz" }, { 0x040e, "hu" }, { 0x041f, "tr" },
        { 0x0401, "ara" }, { 0x040d, "il" }, { 0x041e, "th" },
        { 0x0422, "ua" }, { 0x0418, "ro" }, { 0x0408, "gr" },
        { 0x0402, "bg" }, { 0x041a, "hr" }, { 0x041b, "sk" }, { 0x0424, "si" },
        { 0x0425, "ee" }, { 0x0426, "lv" }, { 0x0427, "lt" },
        { 0x040f, "is" }, { 0x041c, "al" }, { 0x0420, "pk" }, { 0x0423, "by" },
        { 0x0429, "ir" }, { 0x042a, "vn" }, { 0x042b, "am" }, { 0x042c, "az" },
        { 0x0437, "ge" }, { 0x0439, "in" }, { 0x043a, "mt" }, { 0x043f, "kz" },
        { 0x0c1a, "rs" }, { 0x042f, "mk" }, { 0x0440, "kg" }, { 0x0453, "kh" },
        { 0x0454, "la" }, { 0x045b, "lk" }, { 0x0461, "np" }, { 0x1809, "ie" },
    };
    *variant = "";
    for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); ++i) {
        if (variants[i].klid != klid) continue;
        *variant = variants[i].variant;
        return variants[i].layout;
    }
    uint16_t language = (uint16_t)klid;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i)
        if (map[i].id == language) return map[i].xkb;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i)
        if ((map[i].id & 0x3ff) == (language & 0x3ff)) return map[i].xkb;
    return "";
}

#ifdef _WIN32
#define MANIFEST_PATH_LIMIT MAX_PATH
#define manifest_open(path) _wfopen(path, L"wb")
#else
#define MANIFEST_PATH_LIMIT PATH_MAX
#define manifest_open(path) fopen(path, "wb")
#endif

int asb_linux_write_manifest(const AsbLinuxHostPath *directory, const AsbLinuxHostPath *manifest,
                             const AsbLinuxProvisioning *settings)
{
    if (!settings->user || !settings->user[0] || !settings->password_hash ||
        strncmp(settings->password_hash, "$6$", 3) != 0) return -1;
    const struct { const char *key; const char *value; } markers[] = {
        { "admin-user", settings->user }, { "admin-hash", settings->password_hash },
        { "hostname", settings->hostname }, { "timezone", settings->timezone },
        { "locale", settings->locale }, { "keyboard", settings->keyboard },
        { "keyboard-variant", settings->keyboard_variant }, { "input-method", settings->input_method },
        { "ssh-enabled", settings->ssh_enabled ? "" : NULL },
    };
    FILE *output = manifest_open(manifest);
    if (!output) return -1;
    int result = 0;
    for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); ++i) {
        if (!markers[i].value) continue;
        AsbLinuxHostPath marker[MANIFEST_PATH_LIMIT];
        char path_utf8[MANIFEST_PATH_LIMIT * 3];
#ifdef _WIN32
        int length = swprintf_s(marker, MANIFEST_PATH_LIMIT, L"%ls\\%hs.marker", directory, markers[i].key);
        if (length < 0 || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, marker, -1,
                                               path_utf8, sizeof(path_utf8), NULL, NULL)) {
            result = -1;
            break;
        }
#else
        int length = snprintf(marker, sizeof(marker), "%s/%s.marker", directory, markers[i].key);
        if (length < 0 || (size_t)length >= sizeof(marker)) { result = -1; break; }
        memcpy(path_utf8, marker, (size_t)length + 1);
#endif
        if (strpbrk(path_utf8, "\t\r\n")) { result = -1; break; }
        FILE *file = manifest_open(marker);
        if (!file) { result = -1; break; }
        int written = fputs(markers[i].value, file);
        int closed = fclose(file);
        if (written == EOF || closed != 0 ||
            fprintf(output, "%s\t/etc/appsandbox-%s\n", path_utf8, markers[i].key) < 0) {
            result = -1;
            break;
        }
    }
    if (fclose(output) != 0) result = -1;
    return result;
}
