// ActionSTORE PS2 console service (ps2d)
//
// Runs on the PS5 (started by the SDL app through the console ELF loader, port
// 9021) and gives the app everything it needs over loopback :34283:
//
//   GET  /api/status                 catalogue size, how many games are in the
//                                    PS5SX2 games folder, free space
//   GET  /api/categories             category pills (All / In PS5SX2 / genres)
//   GET  /api/catalog?cat&sort&q&offset&limit
//   GET  /api/game/<id>              one game (serial, size, source url, state, variants)
//   GET  /api/cover/<id>             cover JPG (cached under /data/ps2store/covers)
//   POST /api/download {id, drive}   start a download job (drive: "internal", "ext0", "ext1" or "custom")
//   POST /api/custom-root {path}     set/clear the custom PS5SX2 folder
//   GET  /api/jobs  /api/job/<id>    job list / one job (state, got/total, message, error)
//   ANY  /api/pause/<id>  /api/resume/<id>  /api/cancel/<id>
//   GET  /api/installed              titles present in the PS5SX2 games folder
//   POST /api/remove/<id>            remove a title's disc image from the games folder
//   ANY  /api/shutdown
//
// PS5SX2 (PPSA99203) reads its games from /data/PCSX2/games (root 0); an
// external drive mounted at /mnt/ext0 is read as /mnt/ext0/PCSX2/games (root 1),
// an external drive mounted at /mnt/ext1 is read as /mnt/ext1/PCSX2/games (root 2,
// PS5SX2 scans PCSX2/games on USB and extended-storage drives), and a custom
// folder can be typed in the app (root 3). Every detection check (games,
// removal) looks at all roots; a download job writes to the root the user picked:
//   0: /data/PCSX2
//   1: /mnt/ext0/PCSX2
//   2: /mnt/ext1/PCSX2
//   3: <custom folder, e.g. /mnt/usb0/PCSX2>
//
// Every catalogue variant is a disc image source ("k":"disc"): the job
//   1. resolves the source page to a real download URL (rx "vimm": vimm.net
//      PS2 Vault page -> dl2.vimm.net with the page's mediaId + token; rx
//      "direct": the URL is the file), downloads the archive (7z/zip/rar) into
//      /data/ps2store/tmp (resume via Range, rate-limit retry),
//   2. extracts it into a staging folder on the chosen root (regular files and
//      folders only, no absolute or ".." paths),
//   3. moves the disc image it holds (.iso, .bin, .img, .chd, .cso or .zso) to
//      <root>/games/<fn>.<ext> where the PS5SX2 shelf scans, and deletes the
//      archive. State for these is 1 while the image sits in the games folder.
// The old PSN package / RAP / DLC machinery below is kept inert (no catalogue
// entry uses it) so the catalogue/game JSON shape stays compatible.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "svc.h"
#include "ps2psn.h"
#include "vendor/cjson/cJSON.h"
#include "ca.h"
#include <curl/curl.h>
#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#if defined(__PROSPERO__)
#include <ps5/kernel.h>
#endif

#define SVC_VERSION "0.3.0"
#define UA_DEFAULT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36"
#define ACCEPT_LANG_HDR "Accept-Language: en-US,en;q=0.9"
#define MAX_GAMES 14000

/* PS5SX2 (PPSA99203) data roots on the console.
   Root 0: internal data partition (the original path).
   Root 1: external / expansion storage mounted at /mnt/ext0 (a PS5SX2 copy
   installed there keeps its rpcs3 tree under /mnt/ext0/data/homebrew/...).
   Root 2: external / expansion storage mounted at /mnt/ext1 (a PS5SX2 copy
   installed there keeps its rpcs3 tree under /mnt/ext1/data/homebrew/...).
   Root 3: a custom folder - typed in the app or auto-detected under /mnt -
   for installs whose PS5SX2 games folder lives somewhere else. */
#ifndef EMU_ROOT
#define EMU_ROOT "/data/PCSX2"
#endif
#ifndef EMU_ROOT_EXT0
#define EMU_ROOT_EXT0 "/mnt/ext0/PCSX2"
#endif
#ifndef EMU_ROOT_EXT
#define EMU_ROOT_EXT "/mnt/ext1/PCSX2"
#endif
#ifndef EXT0_MOUNT
#define EXT0_MOUNT "/mnt/ext0"
#endif
#ifndef EXT1_MOUNT
#define EXT1_MOUNT "/mnt/ext1"
#endif
#ifndef CUSTOM_ROOT_FILE
#define CUSTOM_ROOT_FILE DATA_ROOT "/custom-root.txt"
#endif
#define EMU_ROOT_COUNT 4
/* internal-root path macros kept for the status/debug output */
#ifndef EMU_GAMES
#define EMU_GAMES EMU_ROOT "/games"
#endif
#ifndef EMU_EXDATA
#define EMU_EXDATA EMU_ROOT "/dev_hdd0/home/00000001/exdata"
#endif
#ifndef EMU_GAMEDIR
#define EMU_GAMEDIR EMU_ROOT "/dev_hdd0/game"
#endif

static pthread_mutex_t g_custom_root_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_custom_root[512];

static void custom_root_get(char* out, size_t cap) {
    pthread_mutex_lock(&g_custom_root_lock);
    snprintf(out, cap, "%s", g_custom_root);
    pthread_mutex_unlock(&g_custom_root_lock);
}
static void custom_root_set(const char* path) {
    pthread_mutex_lock(&g_custom_root_lock);
    snprintf(g_custom_root, sizeof g_custom_root, "%s", path ? path : "");
    pthread_mutex_unlock(&g_custom_root_lock);
}
/* Normalise a user path: absolute, no "..", no control/quote characters, no
   trailing slash; a ".../rpcs3/games" path is folded back to ".../rpcs3". */
static int custom_root_normalize(const char* in, char* out, size_t cap) {
    if (!in || !cap) return -1;
    while (*in == ' ' || *in == '\t') in++;
    size_t n = strlen(in);
    while (n > 0 && (in[n - 1] == ' ' || in[n - 1] == '\t' || in[n - 1] == '\r' || in[n - 1] == '\n')) n--;
    if (n == 0 || in[0] != '/' || n >= 600) return -1;
    char tmp[640];
    memcpy(tmp, in, n);
    tmp[n] = 0;
    for (const char* p = tmp; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == '"' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '<' || c == '>' ||
            c == '|')
            return -1;
    }
    for (char* p = tmp; *p;) {
        while (*p == '/') p++;
        char* seg = p;
        while (*p && *p != '/') p++;
        if ((size_t)(p - seg) == 2 && seg[0] == '.' && seg[1] == '.') return -1;
    }
    size_t l = strlen(tmp);
    while (l > 1 && tmp[l - 1] == '/') tmp[--l] = 0;
    if (l > 6 && !strcasecmp(tmp + l - 6, "/games")) {
        tmp[l - 6] = 0;
        l -= 6;
        while (l > 1 && tmp[l - 1] == '/') tmp[--l] = 0;
    }
    if (tmp[0] != '/' || tmp[1] == 0 || strlen(tmp) + 1 > cap) return -1;
    snprintf(out, cap, "%s", tmp);
    return 0;
}
/* Stored custom folder (/data/ps2store/custom-root.txt), else a PS5SX2 tree
   found under another mount (e.g. /mnt/usb0, /mnt/ext2): auto-detected so a
   console whose games folder is not in the two default places still finds
   its games and opens the store with a ready custom destination. */
static void custom_root_load(void) {
    char raw[512] = "", norm[512] = "";
    FILE* f = fopen(CUSTOM_ROOT_FILE, "rb");
    if (f) {
        size_t n = fread(raw, 1, sizeof raw - 1, f);
        raw[n] = 0;
        fclose(f);
        if (custom_root_normalize(raw, norm, sizeof norm) == 0) custom_root_set(norm);
    }
    char cur[512];
    custom_root_get(cur, sizeof cur);
    if (!cur[0]) {
        DIR* d = opendir("/mnt");
        if (d) {
            struct dirent* e;
            while ((e = readdir(d)) != NULL && !cur[0]) {
                if (e->d_name[0] == '.') continue;
                static const char* const pats[4] = {
                    "/mnt/%s/PCSX2",
                    "/mnt/%s/PS5SX2/PCSX2",
                    "/mnt/%s/PS5SX2",
                    "/mnt/%s/data/PCSX2",
                };
                for (int i = 0; i < 4 && !cur[0]; i++) {
                    char cand[640], cn[512];
                    snprintf(cand, sizeof cand, pats[i], e->d_name);
                    if (!strcmp(cand, EMU_ROOT) || !strcmp(cand, EMU_ROOT_EXT)) continue;
                    struct stat st;
                    if (stat(cand, &st) == 0 && S_ISDIR(st.st_mode) &&
                        custom_root_normalize(cand, cn, sizeof cn) == 0) {
                        custom_root_set(cn);
                        custom_root_get(cur, sizeof cur);
                    }
                }
            }
            closedir(d);
        }
    }
    if (cur[0]) slog("custom root: %s (present=%d)", cur, access(cur, F_OK) == 0 ? 1 : 0);
}
static void emu_root_path(int root, char* out, size_t cap) {
    if (root == 1) snprintf(out, cap, "%s", EMU_ROOT_EXT0);
    else if (root == 2) snprintf(out, cap, "%s", EMU_ROOT_EXT);
    else if (root == 3) custom_root_get(out, cap);
    else snprintf(out, cap, "%s", EMU_ROOT);
}
static const char* emu_root_id(int root) {
    return root == 1 ? "ext0" : root == 2 ? "ext1" : root == 3 ? "custom" : "internal";
}
/* "ext0" -> 1, "ext1" / "external" / "ext" -> 2, "internal" -> 0, "custom" -> 3, unknown -> -1 */
static int emu_root_parse(const char* s) {
    if (!s || !*s) return -1;
    if (!strcasecmp(s, "ext0")) return 1;
    if (!strcasecmp(s, "ext1") || !strcasecmp(s, "external") || !strcasecmp(s, "ext")) return 2;
    if (!strcasecmp(s, "internal") || !strcasecmp(s, "int") || !strcasecmp(s, "data")) return 0;
    if (!strcasecmp(s, "custom")) return 3;
    return -1;
}
static int emu_root_present(int root) {
    char p[512];
    emu_root_path(root, p, sizeof p);
    return p[0] && access(p, F_OK) == 0;
}
/* Can a job target this root? Internal is always creatable; external only when
   the /mnt/ext0 or /mnt/ext1 mount (or the emulator root on it) is there;
   custom when its mount point is there (the nested folders are created on
   download). */
static int emu_root_usable(int root) {
    if (root == 0) return 1;
    if (root == 1) return access(EXT0_MOUNT, F_OK) == 0 || access(EMU_ROOT_EXT0, F_OK) == 0;
    if (root == 2) return access(EXT1_MOUNT, F_OK) == 0 || access(EMU_ROOT_EXT, F_OK) == 0;
    if (root != 3) return 0;
    char p[512];
    emu_root_path(3, p, sizeof p);
    if (!p[0]) return 0;
    if (access(p, F_OK) == 0) return 1;
    char mnt[96];
    if (!strncmp(p, "/mnt/", 5)) {
        const char* s = p + 5;
        const char* e = strchr(s, '/');
        if (!e) e = s + strlen(s);
        size_t l = (size_t)(e - s);
        if (l == 0 || l > 60) return 0;
        snprintf(mnt, sizeof mnt, "/mnt/%.*s", (int)l, s);
    } else {
        const char* e = strchr(p + 1, '/');
        if (!e) snprintf(mnt, sizeof mnt, "%s", p);
        else {
            size_t l = (size_t)(e - p);
            if (l >= sizeof mnt) return 0;
            memcpy(mnt, p, l);
            mnt[l] = 0;
        }
    }
    struct stat st;
    return stat(mnt, &st) == 0 && S_ISDIR(st.st_mode);
}
static int emu_any_present(void) {
    for (int r = 0; r < EMU_ROOT_COUNT; r++)
        if (emu_root_present(r)) return 1;
    return 0;
}
/* Root used when a request does not name a drive (old app builds): the one
   where PS5SX2 actually is, internal first. */
static int emu_default_root(void) {
    for (int r = 0; r < EMU_ROOT_COUNT; r++)
        if (emu_root_present(r)) return r;
    return 0;
}
static void emu_root_sub(int root, const char* sub, char* out, size_t cap) {
    char base[512];
    emu_root_path(root, base, sizeof base);
    snprintf(out, cap, "%s/%s", base, sub);
}
#define COVER_BASE "https://raw.githubusercontent.com/xlenore/ps2-covers/main/covers/default/"
#define COVER_BASE_FALLBACK "https://cdn.jsdelivr.net/gh/xlenore/ps2-covers@main/covers/default/"
/* inert PSN-package path only (kept for the shared catalogue shape; no PS2 entry uses it) */
#define RAP_BASE "https://raw.githubusercontent.com/PS3-Pro/License-Files/main/files/"
#define RAP_BASE_FALLBACK "https://cdn.jsdelivr.net/gh/PS3-Pro/License-Files@main/files/"

/* ------------------------------------------------------------------ util */

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG_ROTATE_BYTES (2LL * 1024 * 1024)

long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Console firmware reported by the payload runtime (0 on host builds). */
static unsigned int fw_version(void) {
#if defined(__PROSPERO__)
    return kernel_get_fw_version();
#else
    return 0;
#endif
}

/* 0x14100000 -> "14.10" (the hex nibbles are the version digits), 0 -> "unknown" */
static void fw_version_str(unsigned int fw, char* out, size_t cap) {
    if (!fw) { snprintf(out, cap, "unknown"); return; }
    snprintf(out, cap, "%x.%02x", (fw >> 24) & 0xffu, (fw >> 16) & 0xffu);
}

void slog(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_lock);
    {
        struct stat lst;
        if (stat(LOG_FILE, &lst) == 0 && (long long)lst.st_size >= LOG_ROTATE_BYTES) rename(LOG_FILE, LOG_FILE ".1");
    }
    FILE* f = fopen(LOG_FILE, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm* tm = localtime(&t);
        if (tm) fprintf(f, "[%02d:%02d:%02d] ", tm->tm_hour, tm->tm_min, tm->tm_sec);
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_lock);
}

void mkdir_p(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

int ends_ci(const char* s, const char* suf) {
    if (!s || !suf) return 0;
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

int contains_ci(const char* hay, const char* needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (const char* p = hay; *p; p++)
        if (!strncasecmp(p, needle, nl)) return 1;
    return 0;
}

static int is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

void url_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const char* p = in ? in : ""; *p && n + 1 < cap; p++) {
        if (*p == '%' && is_hex(p[1]) && is_hex(p[2])) {
            out[n++] = (char)(hexv(p[1]) * 16 + hexv(p[2]));
            p += 2;
        } else if (*p == '+') {
            out[n++] = ' ';
        } else {
            out[n++] = *p;
        }
    }
    out[n] = 0;
}

void url_encode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out[n++] = (char)c;
        else
            n += (size_t)snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

void safe_filename(const char* in, char* out, size_t cap) {
    const char* base = in ? in : "";
    const char* s1 = strrchr(base, '/');
    if (s1) base = s1 + 1;
    const char* s2 = strrchr(base, '\\');
    if (s2) base = s2 + 1;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)base; *p && n + 1 < cap && n < 200; p++) {
        unsigned char c = *p;
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' ||
            c == '*')
            c = '_';
        out[n++] = (char)c;
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.')) out[--n] = 0;
    if (!out[0]) snprintf(out, cap, "file.bin");
}

void json_escape(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 8 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == '\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else if (c == '\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c < 0x20) n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        else out[n++] = (char)c;
    }
    out[n] = 0;
}

/* ------------------------------------------------------------------ http client (libcurl) */

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    size_t max;
} membuf_t;

static size_t mem_write(char* d, size_t a, size_t b, void* u) {
    membuf_t* m = (membuf_t*)u;
    size_t n = a * b;
    if (m->len + n + 1 > m->max) return 0;
    if (m->len + n + 1 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 16384;
        while (nc < m->len + n + 1) nc *= 2;
        if (nc > m->max) nc = m->max;
        char* nd = realloc(m->data, nc);
        if (!nd) return 0;
        m->data = nd;
        m->cap = nc;
    }
    memcpy(m->data + m->len, d, n);
    m->len += n;
    m->data[m->len] = 0;
    return n;
}

static void membuf_init(membuf_t* m, size_t max) {
    memset(m, 0, sizeof *m);
    m->max = max ? max : 4 * 1024 * 1024;
    m->cap = 8192;
    m->data = malloc(m->cap);
    if (m->data) m->data[0] = 0;
}

static void membuf_free(membuf_t* m) {
    free(m->data);
    m->data = NULL;
    m->len = m->cap = 0;
}

static void curl_common(CURL* c, int timeout) {
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_DEFAULT);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 6L);
}

static CURL* curl_new(void) { return curl_easy_init(); }
static void curl_dispose(CURL* c) {
    if (c) curl_easy_cleanup(c);
}

/* ---- DNS-over-HTTPS pinning (the console resolver does not resolve GitHub) */
static int dl_url_host(const char* url, char* out, size_t cap) {
    out[0] = 0;
    const char* p = strstr(url, "://");
    if (!p) return 0;
    p += 3;
    size_t n = 0;
    while (p[n] && p[n] != '/' && p[n] != ':' && p[n] != '?' && p[n] != '#' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = 0;
    return n > 0;
}

static int doh_lookup_a(const char* host, char ips[][48], int max_ips) {
    static const char* const eps[] = {
        "https://cloudflare-dns.com/dns-query?name=%s&type=A",
        "https://dns.google/resolve?name=%s&type=A",
        "https://1.1.1.1/dns-query?name=%s&type=A",
        NULL};
    int found = 0;
    for (int e = 0; eps[e] && found == 0; e++) {
        char url[400];
        snprintf(url, sizeof url, eps[e], host);
        CURL* c = curl_new();
        if (!c) break;
        curl_common(c, 10);
        curl_easy_setopt(c, CURLOPT_URL, url);
        struct curl_slist* hdr = NULL;
        hdr = curl_slist_append(hdr, "Accept: application/dns-json");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        membuf_t m;
        membuf_init(&m, 65536);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
        CURLcode rc = curl_easy_perform(c);
        long st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        curl_slist_free_all(hdr);
        curl_dispose(c);
        if (rc == CURLE_OK && st == 200 && m.data) {
            cJSON* root = cJSON_Parse(m.data);
            if (root) {
                cJSON* ans = cJSON_GetObjectItem(root, "Answer");
                if (cJSON_IsArray(ans)) {
                    cJSON* it = NULL;
                    cJSON_ArrayForEach(it, ans) {
                        cJSON* type = cJSON_GetObjectItem(it, "type");
                        cJSON* data = cJSON_GetObjectItem(it, "data");
                        if (!type || !cJSON_IsNumber(type) || type->valueint != 1) continue;
                        if (!data || !cJSON_IsString(data) || !data->valuestring) continue;
                        struct in_addr a;
                        if (inet_pton(AF_INET, data->valuestring, &a) != 1) continue;
                        int dup = 0;
                        for (int k = 0; k < found; k++)
                            if (!strcmp(ips[k], data->valuestring)) dup = 1;
                        if (!dup && found < max_ips) snprintf(ips[found++], 48, "%s", data->valuestring);
                    }
                }
                cJSON_Delete(root);
            }
        }
        free(m.data);
    }
    return found;
}

/* Recent DoH answers (the console resolver cannot resolve some hosts - Sony's
   CDN and GitHub included - so the first lookup pays the DoH round trip and
   later requests for the same host reuse the pinned addresses). */
typedef struct {
    char host[128];
    char ips[8][48];
    int n;
    long long at_ms;
} dns_cache_t;
#define DNS_CACHE_N 12
#define DNS_CACHE_TTL_MS (15LL * 60 * 1000)
static dns_cache_t g_dns_cache[DNS_CACHE_N];
static pthread_mutex_t g_dns_lock = PTHREAD_MUTEX_INITIALIZER;

static int dns_cache_get(const char* host, char ips[][48], int max, int* n_out) {
    int found = 0;
    long long now = now_ms();
    pthread_mutex_lock(&g_dns_lock);
    for (int i = 0; i < DNS_CACHE_N; i++) {
        if (g_dns_cache[i].n > 0 && !strcasecmp(g_dns_cache[i].host, host) && now - g_dns_cache[i].at_ms < DNS_CACHE_TTL_MS) {
            int n = g_dns_cache[i].n < max ? g_dns_cache[i].n : max;
            for (int k = 0; k < n; k++) snprintf(ips[k], 48, "%s", g_dns_cache[i].ips[k]);
            *n_out = n;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_dns_lock);
    return found;
}

static void dns_cache_put(const char* host, char ips[][48], int n) {
    if (n <= 0) return;
    long long now = now_ms();
    pthread_mutex_lock(&g_dns_lock);
    int slot = -1, oldest = 0;
    long long oldest_at = now;
    for (int i = 0; i < DNS_CACHE_N; i++) {
        if (g_dns_cache[i].n == 0) { slot = i; break; }
        if (!strcasecmp(g_dns_cache[i].host, host)) { slot = i; break; }
        if (g_dns_cache[i].at_ms < oldest_at) { oldest_at = g_dns_cache[i].at_ms; oldest = i; }
    }
    if (slot < 0) slot = oldest;
    snprintf(g_dns_cache[slot].host, sizeof g_dns_cache[slot].host, "%s", host);
    int k = n < 8 ? n : 8;
    for (int i = 0; i < k; i++) snprintf(g_dns_cache[slot].ips[i], 48, "%s", ips[i]);
    g_dns_cache[slot].n = k;
    g_dns_cache[slot].at_ms = now;
    pthread_mutex_unlock(&g_dns_lock);
}

static void dns_cache_forget(const char* host) {
    if (!host || !*host) return;
    pthread_mutex_lock(&g_dns_lock);
    for (int i = 0; i < DNS_CACHE_N; i++) {
        if (g_dns_cache[i].n > 0 && !strcasecmp(g_dns_cache[i].host, host)) {
            g_dns_cache[i].n = 0;
            g_dns_cache[i].host[0] = 0;
        }
    }
    pthread_mutex_unlock(&g_dns_lock);
}

/* out_n == NULL: only build the pin list from cached addresses (no DoH query).
   out_n != NULL: resolve via DoH when the cache has no fresh answer. */
static struct curl_slist* doh_pin(const char* url, int* out_n) {
    if (out_n) *out_n = 0;
    char host[128] = {0};
    if (!dl_url_host(url, host, sizeof host)) return NULL;
    char ips[8][48];
    int n = 0;
    if (!dns_cache_get(host, ips, 8, &n)) {
        if (!out_n) return NULL;
        n = doh_lookup_a(host, ips, 8);
        if (n <= 0) return NULL;
        dns_cache_put(host, ips, n);
    }
    int port = !strncasecmp(url, "https://", 8) ? 443 : 80;
    struct curl_slist* list = NULL;
    for (int i = 0; i < n; i++) {
        char rule[200];
        snprintf(rule, sizeof rule, "%s:%d:%s", host, port, ips[i]);
        list = curl_slist_append(list, rule);
    }
    if (out_n) *out_n = n;
    return list;
}

/* Small GET into memory. Returns 0 on HTTP 200/206 (out data valid, len set), -1 otherwise.
   eff (optional) gets the final URL after redirects (curl follows up to 6). */
static int http_get_mem_eff(const char* url, membuf_t* m, long* status_out, int timeout, char* eff, size_t effcap) {
    int attempt = 0;
    if (eff && effcap) eff[0] = 0;
    for (attempt = 0; attempt < 3; attempt++) {
        CURL* c = curl_new();
        if (!c) return -1;
        curl_common(c, timeout);
        curl_easy_setopt(c, CURLOPT_URL, url);
        m->len = 0;
        if (m->data) m->data[0] = 0;
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, m);
        struct curl_slist* pin = attempt == 0 ? doh_pin(url, NULL) : doh_pin(url, &(int){0});
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        char errbuf[CURL_ERROR_SIZE];
        errbuf[0] = 0;
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
        CURLcode rc = curl_easy_perform(c);
        long st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (eff && effcap) {
            char* eu = NULL;
            if (curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eu) == CURLE_OK && eu) snprintf(eff, effcap, "%s", eu);
        }
        if (pin) curl_slist_free_all(pin);
        curl_dispose(c);
        if (status_out) *status_out = st;
        if (rc == CURLE_OK && (st == 200 || st == 206)) return 0;
        if (st == 404 || st == 410 || st == 403) return -1; /* permanent answer: retrying just wastes requests */
        if (rc == CURLE_COULDNT_RESOLVE_HOST && attempt == 0) continue; /* next attempt pins via DoH */
        {
            char host[128];
            if (dl_url_host(url, host, sizeof host)) dns_cache_forget(host);
        }
        usleep(300000);
    }
    return -1;
}

static int http_get_mem(const char* url, membuf_t* m, long* status_out, int timeout) {
    return http_get_mem_eff(url, m, status_out, timeout, NULL, 0);
}

/* Small form POST into memory (romsfun's admin-ajax ticket calls). Returns 0
   on HTTP 200 with the body in m, -1 otherwise. referer may be NULL. */
static int http_post_mem(const char* url, const char* referer, const char* form, membuf_t* m, long* status_out,
                         int timeout) {
    if (status_out) *status_out = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        CURL* c = curl_new();
        if (!c) return -1;
        curl_common(c, timeout);
        curl_easy_setopt(c, CURLOPT_URL, url);
        m->len = 0;
        if (m->data) m->data[0] = 0;
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, m);
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, form);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(form));
        struct curl_slist* hdr = NULL;
        hdr = curl_slist_append(hdr, "Accept: */*");
        hdr = curl_slist_append(hdr, "Content-Type: application/x-www-form-urlencoded; charset=UTF-8");
        hdr = curl_slist_append(hdr, "X-Requested-With: XMLHttpRequest");
        if (referer && referer[0]) {
            char rb[800];
            snprintf(rb, sizeof rb, "Referer: %s", referer);
            hdr = curl_slist_append(hdr, rb);
        }
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        struct curl_slist* pin = attempt == 0 ? doh_pin(url, NULL) : doh_pin(url, &(int){0});
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        CURLcode rc = curl_easy_perform(c);
        long st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (pin) curl_slist_free_all(pin);
        curl_slist_free_all(hdr);
        curl_dispose(c);
        if (status_out) *status_out = st;
        if (rc == CURLE_OK && st == 200) return 0;
        {
            char host[128];
            if (dl_url_host(url, host, sizeof host)) dns_cache_forget(host);
        }
        usleep(300000);
    }
    return -1;
}

/* ------------------------------------------------------------------ catalogue */
/* One line of catalog.jsonl = one TITLE with its regional variants:
     {"id":165,"t":"1942: Joint Strike","v":[{"id":165,"tid":"NPUB30024",...},{"id":1475,...}]}
   The flat pre-grouping format (one game per line) is still accepted: it becomes
   a title with a single variant. */

/* One DLC add-on that belongs to a regional variant (same Title ID). */
typedef struct {
    char cid[80];
    char name[160];
    char pkg[640];
    char rh[40];
    long long size;
    int rk; /* 0 none, 1 hex, 2 repo */
} dlc_t;

typedef struct {
    int id;
    char tid[16];
    char cid[80];
    char title[220];
    char region[12];
    char date[12];
    char pkg[640];
    char rh[40];
    long long size;
    long long ts;
    int rk; /* 0 none, 1 hex, 2 repo */
    int cv;
    char cover_url[200]; /* IGDB cover fallback (catalogue field "cu") */
    int group;
    int dlc_off; /* range in g_dlcs */
    int ndlc;
    int kind;      /* 0 = PSN package, 1 = disc/archive source ("k":"disc") */
    char rx[16];   /* disc resolver: "vimm", "direct", "psn" (PS2 Classic .pkg) */
    char fn[160];  /* disc: games-folder name (stem for <fn>.iso / .bin / ...) */
    long long mid; /* vimm media id (catalogue "mid"; 0 = the vault page's own default) */
    char klic[40]; /* psn: 16-byte RAP key (hex) from the PSN-Content database */
    /* download mirrors tried before the catalogue source (vimm's dl2 file host
       for PS2 answers HTTP 500; these keep the game downloadable):
       "mu"/"mn" = a direct file URL (CHD Station .chd, romspedia archive),
       "rs" = romsfun.com coordinates "slug/gid/n" (its link is minted per job). */
    char mu[640];
    char mn[24];
    char rs[96];
    long long rs_gid;
    int rs_n;
} game_t;

#define MAX_GROUPS 8000
#define MAX_VARS 24

/* Genre category bitmask on catalogue titles ("g"). Keep the order in sync
   with GENRE_DEFS in catalog/build_catalog.mjs. */
#define GENRE_N 13
static const char* const GENRE_NAMES[GENRE_N] = {
    "Action", "Adventure", "Shooter", "RPG", "Strategy", "Puzzle", "Platform",
    "Racing", "Sports", "Simulator", "Arcade", "Music", "Casual",
};

typedef struct {
    int id; /* group id = its first variant's id */
    char title[220];
    int v[MAX_VARS]; /* indices into g_games */
    int n;
    int reg_mask; /* 1 EU, 2 US, 4 JP, 8 ASIA */
    unsigned int gmask; /* genre bitmask from the catalogue ("g") */
    int cv;
    char cover_tid[16];
    char cover_url[200]; /* IGDB cover fallback used when no PSN cover file loads */
    long long ts;
} group_t;

static game_t* g_games;
static int g_ngames;
static group_t* g_groups;
static int g_ngroups;
static dlc_t* g_dlcs;
static int g_ndlcs;
static int g_dlcs_cap;
static pthread_mutex_t g_cat_lock = PTHREAD_MUTEX_INITIALIZER;

static int dlc_push(const dlc_t* d) {
    if (g_ndlcs >= g_dlcs_cap) {
        int nc = g_dlcs_cap ? g_dlcs_cap * 2 : 1024;
        dlc_t* p = realloc(g_dlcs, (size_t)nc * sizeof(dlc_t));
        if (!p) return -1;
        g_dlcs = p;
        g_dlcs_cap = nc;
    }
    g_dlcs[g_ndlcs++] = *d;
    return 0;
}

static int region_bit(const char* r) {
    if (!strcasecmp(r, "EU")) return 1;
    if (!strcasecmp(r, "US")) return 2;
    if (!strcasecmp(r, "JP")) return 4;
    if (!strcasecmp(r, "ASIA")) return 8;
    return 0;
}

static int parse_variant(cJSON* o, game_t* g) {
    memset(g, 0, sizeof *g);
    cJSON* it = cJSON_GetObjectItem(o, "id");
    cJSON* jtid = cJSON_GetObjectItem(o, "tid");
    cJSON* x;
    if (!cJSON_IsNumber(it)) return -1;
    if ((x = cJSON_GetObjectItem(o, "k")) && cJSON_IsString(x) && x->valuestring && !strcmp(x->valuestring, "disc")) g->kind = 1;
    if ((x = cJSON_GetObjectItem(o, "rx")) && cJSON_IsString(x) && x->valuestring) snprintf(g->rx, sizeof g->rx, "%.15s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "fn")) && cJSON_IsString(x) && x->valuestring) snprintf(g->fn, sizeof g->fn, "%.159s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "mid")) && cJSON_IsNumber(x)) g->mid = (long long)x->valuedouble;
    if ((x = cJSON_GetObjectItem(o, "mu")) && cJSON_IsString(x) && x->valuestring)
        snprintf(g->mu, sizeof g->mu, "%.639s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "mn")) && cJSON_IsString(x) && x->valuestring)
        snprintf(g->mn, sizeof g->mn, "%.23s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "rs")) && cJSON_IsString(x) && x->valuestring) {
        /* "slug/gid/n" */
        const char* s1 = strchr(x->valuestring, '/');
        const char* s2 = s1 ? strchr(s1 + 1, '/') : NULL;
        if (s1 && s2 && s1 - x->valuestring < (long)sizeof g->rs) {
            snprintf(g->rs, sizeof g->rs, "%.*s", (int)(s1 - x->valuestring), x->valuestring);
            g->rs_gid = atoll(s1 + 1);
            g->rs_n = atoi(s2 + 1);
            if (g->rs_gid <= 0 || g->rs_n <= 0) g->rs_gid = 0;
            if (!g->mn[0]) snprintf(g->mn, sizeof g->mn, "romsfun");
        }
    }
    if ((x = cJSON_GetObjectItem(o, "kl")) && cJSON_IsString(x) && x->valuestring)
        snprintf(g->klic, sizeof g->klic, "%.39s", x->valuestring);
    if (!cJSON_IsString(jtid) || !jtid->valuestring[0]) {
        if (g->kind != 1 || !g->fn[0]) return -1; /* disc entries may have no Title ID */
    }
    g->id = it->valueint;
    if (jtid && cJSON_IsString(jtid)) snprintf(g->tid, sizeof g->tid, "%s", jtid->valuestring);
    if ((x = cJSON_GetObjectItem(o, "cid")) && cJSON_IsString(x)) snprintf(g->cid, sizeof g->cid, "%s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "r")) && cJSON_IsString(x)) snprintf(g->region, sizeof g->region, "%s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "d")) && cJSON_IsString(x)) snprintf(g->date, sizeof g->date, "%.10s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "u")) && cJSON_IsString(x)) snprintf(g->pkg, sizeof g->pkg, "%s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "sz")) && cJSON_IsNumber(x)) g->size = (long long)x->valuedouble;
    if ((x = cJSON_GetObjectItem(o, "ts")) && cJSON_IsNumber(x)) g->ts = (long long)x->valuedouble;
    if ((x = cJSON_GetObjectItem(o, "cv")) && cJSON_IsNumber(x)) g->cv = x->valueint;
    if ((x = cJSON_GetObjectItem(o, "cu")) && cJSON_IsString(x) && x->valuestring)
        snprintf(g->cover_url, sizeof g->cover_url, "%s", x->valuestring);
    if ((x = cJSON_GetObjectItem(o, "rk")) && cJSON_IsString(x) && x->valuestring) {
        if (!strcmp(x->valuestring, "hex")) g->rk = 1;
        else if (!strcmp(x->valuestring, "repo")) g->rk = 2;
        else g->rk = 0;
    }
    if ((x = cJSON_GetObjectItem(o, "rh")) && cJSON_IsString(x)) snprintf(g->rh, sizeof g->rh, "%s", x->valuestring);
    g->dlc_off = g_ndlcs;
    g->ndlc = 0;
    if ((x = cJSON_GetObjectItem(o, "dlc")) && cJSON_IsArray(x)) {
        int nd = cJSON_GetArraySize(x);
        for (int i = 0; i < nd; i++) {
            cJSON* e = cJSON_GetArrayItem(x, i);
            cJSON* jc = cJSON_GetObjectItem(e, "cid");
            cJSON* ju = cJSON_GetObjectItem(e, "u");
            if (!cJSON_IsString(jc) || !jc->valuestring[0] || !cJSON_IsString(ju) || !ju->valuestring[0]) continue;
            dlc_t d;
            memset(&d, 0, sizeof d);
            snprintf(d.cid, sizeof d.cid, "%s", jc->valuestring);
            snprintf(d.pkg, sizeof d.pkg, "%s", ju->valuestring);
            cJSON* jn = cJSON_GetObjectItem(e, "n");
            if (cJSON_IsString(jn) && jn->valuestring) snprintf(d.name, sizeof d.name, "%.150s", jn->valuestring);
            if (!d.name[0]) snprintf(d.name, sizeof d.name, "%s", d.cid);
            cJSON* jsz = cJSON_GetObjectItem(e, "sz");
            if (cJSON_IsNumber(jsz)) d.size = (long long)jsz->valuedouble;
            cJSON* jrk = cJSON_GetObjectItem(e, "rk");
            if (cJSON_IsString(jrk) && jrk->valuestring) {
                if (!strcmp(jrk->valuestring, "hex")) d.rk = 1;
                else if (!strcmp(jrk->valuestring, "repo")) d.rk = 2;
            }
            cJSON* jrh = cJSON_GetObjectItem(e, "rh");
            if (cJSON_IsString(jrh) && jrh->valuestring) snprintf(d.rh, sizeof d.rh, "%s", jrh->valuestring);
            if (dlc_push(&d) == 0) g->ndlc++;
        }
    }
    if (!g->pkg[0]) return -1;
    return 0;
}

static void group_add_line(cJSON* o) {
    if (g_ngroups >= MAX_GROUPS) return;
    cJSON* jv = cJSON_GetObjectItem(o, "v");
    cJSON* jt = cJSON_GetObjectItem(o, "t");
    cJSON* jid = cJSON_GetObjectItem(o, "id");
    const char* title = (cJSON_IsString(jt) && jt->valuestring) ? jt->valuestring : "";
    group_t* gr = &g_groups[g_ngroups];
    memset(gr, 0, sizeof *gr);
    snprintf(gr->title, sizeof gr->title, "%s", title);
    cJSON* jg = cJSON_GetObjectItem(o, "g");
    if (cJSON_IsNumber(jg)) gr->gmask = (unsigned int)jg->valuedouble;
    if (cJSON_IsArray(jv)) {
        int nv = cJSON_GetArraySize(jv);
        for (int i = 0; i < nv && gr->n < MAX_VARS && g_ngames < MAX_GAMES; i++) {
            cJSON* e = cJSON_GetArrayItem(jv, i);
            game_t* g = &g_games[g_ngames];
            if (parse_variant(e, g) != 0) continue;
            g->group = g_ngroups;
            snprintf(g->title, sizeof g->title, "%s", title);
            if (gr->n == 0) gr->id = g->id;
            gr->v[gr->n++] = g_ngames++;
            gr->reg_mask |= region_bit(g->region);
            if (g->ts > gr->ts) gr->ts = g->ts;
            if (!gr->cv && g->cv) { gr->cv = 1; snprintf(gr->cover_tid, sizeof gr->cover_tid, "%s", g->tid); }
            if (!gr->cover_url[0] && g->cover_url[0])
                snprintf(gr->cover_url, sizeof gr->cover_url, "%s", g->cover_url);
        }
    } else if (g_ngames < MAX_GAMES) {
        /* flat line (single game, pre-grouping catalogue format) */
        game_t* g = &g_games[g_ngames];
        if (parse_variant(o, g) == 0) {
            g->group = g_ngroups;
            snprintf(g->title, sizeof g->title, "%s", title);
            gr->id = cJSON_IsNumber(jid) ? jid->valueint : g->id;
            gr->v[gr->n++] = g_ngames++;
            gr->reg_mask |= region_bit(g->region);
            gr->ts = g->ts;
            if (g->cv) { gr->cv = 1; snprintf(gr->cover_tid, sizeof gr->cover_tid, "%s", g->tid); }
            if (g->cover_url[0]) snprintf(gr->cover_url, sizeof gr->cover_url, "%s", g->cover_url);
        }
    }
    if (gr->n > 0) {
        /* a group has cover art when a PSN cover file or an IGDB fallback URL exists */
        if (!gr->cv && gr->cover_url[0]) gr->cv = 1;
        g_ngroups++;
    }
}

static void load_catalog(void) {
    if (!g_games) g_games = calloc(MAX_GAMES, sizeof(game_t));
    if (!g_groups) g_groups = calloc(MAX_GROUPS, sizeof(group_t));
    if (!g_games || !g_groups) { slog("catalogue: out of memory"); return; }
    const char* paths[3] = {CATALOG_FILE, APP0_CATALOG, HOMEBREW_CATALOG};
    const char* path = NULL;
    FILE* f = NULL;
    for (int i = 0; i < 3 && !f; i++) {
        path = paths[i];
        f = fopen(path, "r");
    }
    if (!f) {
        slog("catalogue: no catalog.jsonl in " CATALOG_FILE ", " APP0_CATALOG " or " HOMEBREW_CATALOG);
        return;
    }
    static char line[262144]; /* catalogue lines carry every DLC (up to ~27 KB today) */
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n < 10) continue;
        cJSON* o = cJSON_Parse(line);
        if (!o) continue;
        cJSON* it = cJSON_GetObjectItem(o, "t");
        if (!cJSON_IsString(it) || !it->valuestring[0]) { cJSON_Delete(o); continue; }
        group_add_line(o);
        cJSON_Delete(o);
    }
    fclose(f);
    slog("catalogue: loaded %d titles (%d regional versions, %d DLC) from %s", g_ngroups, g_ngames, g_ndlcs, path);
}

static group_t* find_group_by_uid_locked(int uid) {
    if (!g_groups) return NULL;
    for (int i = 0; i < g_ngroups; i++) {
        group_t* gr = &g_groups[i];
        if (gr->id == uid) return gr;
        for (int k = 0; k < gr->n; k++)
            if (g_games[gr->v[k]].id == uid) return gr;
    }
    return NULL;
}

static game_t* find_uid_locked(int uid) {
    if (!g_games) return NULL;
    for (int i = 0; i < g_ngames; i++)
        if (g_games[i].id == uid) return &g_games[i];
    return NULL;
}

/* file name of a package in the emulator games folder:
   <TitleID>-<last part of the Content ID>.pkg (unique per content id) */
static void content_pkg_name(const char* tid, const char* cid, char* out, size_t cap) {
    const char* tail = cid;
    const char* dash = strrchr(cid, '-');
    if (dash && dash[1]) tail = dash + 1;
    char clean[64];
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)tail; *p && n + 1 < sizeof clean && n < 40; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '_' || c == '.') clean[n++] = (char)c;
        else clean[n++] = '_';
    }
    clean[n] = 0;
    if (!n) snprintf(clean, sizeof clean, "game");
    snprintf(out, cap, "%s-%s.pkg", tid, clean);
}
static void game_pkg_name(const game_t* g, char* out, size_t cap) { content_pkg_name(g->tid, g->cid, out, cap); }
static void dlc_pkg_name(const game_t* g, const dlc_t* d, char* out, size_t cap) { content_pkg_name(g->tid, d->cid, out, cap); }

/* A DLC package is 'in a games folder' when its file is there with the
   catalogue size (or, if the size is unknown, any non-empty file). Checked per
   root and across all roots (internal + /mnt/ext0 + /mnt/ext1). */
static int dlc_pkg_present_in_root(const game_t* g, const dlc_t* d, int root) {
    char name[160], p[900], base[512];
    emu_root_path(root, base, sizeof base);
    if (!base[0]) return 0;
    dlc_pkg_name(g, d, name, sizeof name);
    snprintf(p, sizeof p, "%s/games/%s", base, name);
    struct stat st;
    if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (d->size > 0) return (long long)st.st_size == d->size;
    return st.st_size > 0;
}

static int dlc_pkg_present(const game_t* g, const dlc_t* d) {
    for (int r = 0; r < EMU_ROOT_COUNT; r++)
        if (dlc_pkg_present_in_root(g, d, r)) return 1;
    return 0;
}

static int file_exists(const char* p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* Disc image extensions the PS5SX2 shelf lists (fe_games.cpp IsDiscImageName). */
static const char* const DISC_EXTS[] = {".iso", ".bin", ".img", ".chd", ".cso", ".zso"};
#define DISC_EXT_N ((int)(sizeof DISC_EXTS / sizeof DISC_EXTS[0]))
static int is_disc_ext(const char* name) {
    for (int i = 0; i < DISC_EXT_N; i++)
        if (ends_ci(name, DISC_EXTS[i])) return 1;
    return 0;
}
/* Games-folder listing cache: a hash set of entry names per root, refreshed
   every 2 s (or invalidated when a job finishes / files are removed). The
   counts and the In PS5SX2 filter walk the whole 6400-title catalogue, so
   probing each variant against a hash set beats six stat() calls per title
   per poll by a wide margin. */
#define GSCAN_BUCKETS 4096
typedef struct gsname {
    struct gsname* next;
    char name[160];
} gsname_t;
typedef struct {
    gsname_t* b[GSCAN_BUCKETS];
    long long at_ms;
    int valid;
} gscan_t;
static gscan_t g_gscan[EMU_ROOT_COUNT];
static pthread_mutex_t g_gscan_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned int gs_hash(const char* s) {
    unsigned int h = 5381;
    for (; *s; s++) h = h * 33u ^ (unsigned char)tolower((unsigned char)*s);
    return h;
}
static void gscan_clear(gscan_t* c) {
    for (int i = 0; i < GSCAN_BUCKETS; i++) {
        gsname_t* n = c->b[i];
        while (n) {
            gsname_t* nx = n->next;
            free(n);
            n = nx;
        }
        c->b[i] = NULL;
    }
    c->at_ms = 0;
    c->valid = 0;
}
static void gscan_invalidate_all(void) {
    pthread_mutex_lock(&g_gscan_lock);
    for (int r = 0; r < EMU_ROOT_COUNT; r++) g_gscan[r].valid = 0;
    pthread_mutex_unlock(&g_gscan_lock);
}
static void gscan_refresh(int root) {
    gscan_t* c = &g_gscan[root];
    long long now = now_ms();
    pthread_mutex_lock(&g_gscan_lock);
    if (!c->valid || now - c->at_ms > 2000) {
        gscan_clear(c);
        char base[512], dir[600];
        emu_root_path(root, base, sizeof base);
        if (base[0]) {
            snprintf(dir, sizeof dir, "%s/games", base);
            DIR* d = opendir(dir);
            if (d) {
                struct dirent* e;
                while ((e = readdir(d))) {
                    if (e->d_name[0] == '.') continue;
                    unsigned int h = gs_hash(e->d_name) % GSCAN_BUCKETS;
                    gsname_t* n = malloc(sizeof *n);
                    if (!n) continue;
                    snprintf(n->name, sizeof n->name, "%s", e->d_name);
                    n->next = c->b[h];
                    c->b[h] = n;
                }
                closedir(d);
            }
        }
        c->at_ms = now;
        c->valid = 1;
    }
    pthread_mutex_unlock(&g_gscan_lock);
}
static int gscan_has(int root, const char* name) {
    gscan_t* c = &g_gscan[root];
    unsigned int h = gs_hash(name) % GSCAN_BUCKETS;
    int hit = 0;
    pthread_mutex_lock(&g_gscan_lock);
    for (gsname_t* n = c->b[h]; n; n = n->next)
        if (!strcasecmp(n->name, name)) {
            hit = 1;
            break;
        }
    pthread_mutex_unlock(&g_gscan_lock);
    return hit;
}

/* A disc title lives in the games folder under its own name ("fn"): a disc
   image <fn>.iso / .bin / .img / .chd / .cso / .zso (what the PS5SX2 shelf
   scan picks up), or a folder <fn>/ (PS5SX2 lists the images inside it). */
static int disc_present_in_root(const game_t* g, int root) {
    if (!g->fn[0] || root < 0 || root >= EMU_ROOT_COUNT) return 0;
    gscan_refresh(root);
    char nm[200];
    for (int i = 0; i < DISC_EXT_N; i++) {
        snprintf(nm, sizeof nm, "%s%s", g->fn, DISC_EXTS[i]);
        if (gscan_has(root, nm)) return 1;
    }
    if (gscan_has(root, g->fn)) return 1;
    return 0;
}

/* State of a game in ONE emulator root:
   0 = not downloaded, 1 = package in this root's games folder (waits for
   emulator), 2 = installed in the emulator (dev_hdd0/game/<TitleID> exists). */
static int game_state_in_root(const game_t* g, int root) {
    char p[900], name[160], base[512];
    if (g->kind == 1) return disc_present_in_root(g, root) ? 1 : 0;
    emu_root_path(root, base, sizeof base);
    if (!base[0]) return 0;
    snprintf(p, sizeof p, "%s/dev_hdd0/game/%s", base, g->tid);
    struct stat st;
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) return 2;
    game_pkg_name(g, name, sizeof name);
    snprintf(p, sizeof p, "%s/games/%s", base, name);
    if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) return 1;
    return 0;
}

/* Best state across both roots; root_out gets the root that matched. */
static int game_state_root(const game_t* g, int* root_out) {
    int best = 0, bestroot = -1;
    for (int r = 0; r < EMU_ROOT_COUNT; r++) {
        int s = game_state_in_root(g, r);
        if (s > best) {
            best = s;
            bestroot = r;
            if (best == 2) break;
        }
    }
    if (root_out) *root_out = bestroot;
    return best;
}

/* 0 = not downloaded, 1 = package in a PS5SX2 games folder (waits for emulator),
   2 = installed in the emulator (dev_hdd0/game/<TitleID> exists) */
static int game_state(const game_t* g) { return game_state_root(g, NULL); }

/* Root that holds the game (installed preferred, then package), -1 if none. */
static int game_root(const game_t* g) {
    int r = -1;
    game_state_root(g, &r);
    return r;
}

/* title state = the best state any regional variant of it is in */
static int group_state(const group_t* gr) {
    int st = 0;
    for (int k = 0; k < gr->n; k++) {
        int s = game_state(&g_games[gr->v[k]]);
        if (s > st) st = s;
        if (st == 2) break;
    }
    return st;
}

/* "US", "US . EU", ... (distinct regions of the group, in variant order) */
static void group_regions_str(const group_t* gr, char* out, size_t cap) {
    out[0] = 0;
    size_t o = 0;
    for (int k = 0; k < gr->n && o + 12 < cap; k++) {
        const char* r = g_games[gr->v[k]].region;
        if (!r[0]) continue;
        int dup = 0;
        for (int j = 0; j < k; j++)
            if (!strcasecmp(g_games[gr->v[j]].region, r)) dup = 1;
        if (dup) continue;
        o += (size_t)snprintf(out + o, cap - o, "%s%s", o ? " \xC2\xB7 " : "", r);
    }
}

/* ------------------------------------------------------------------ jobs */

enum { JS_NONE = 0, JS_QUEUED = 1, JS_DOWNLOADING = 2, JS_RAP = 3, JS_DONE = 4, JS_FAILED = 5, JS_CANCELLED = 6, JS_PAUSED = 7, JS_EXTRACT = 8 };

typedef struct {
    int used;
    int id;
    int uid;
    char title[220];
    char tid[16];
    char cid[80];
    char pkg_url[640];
    char pkg_name[160];
    int rk;
    char rh[40];
    long long size;
    int root;         /* emulator root this job writes to: 0 internal, 1 /mnt/ext0, 2 /mnt/ext1 */
    int skip_main;    /* the game is already installed: fetch only its missing DLCs */
    int kind;         /* 0 = PSN package, 1 = disc/archive (download -> extract -> games folder) */
    char rx[16];      /* disc resolver: "vimm", "direct", "psn" */
    char fn[160];     /* disc: games-folder name (stem for <fn>.iso / .bin / ...) */
    long long mid;    /* disc: vimm media id */
    char klic[40];    /* disc psn: 16-byte RAP key (hex) */
    char mu[640];     /* disc mirror: direct URL (chdstation .chd / romspedia archive) */
    char mn[24];      /* disc mirror name */
    char rs[96];      /* disc mirror: romsfun slug */
    long long rs_gid; /* disc mirror: romsfun game id (>0 = resolve via romsfun) */
    int rs_n;         /* disc mirror: romsfun file number */
    int ndlc;
    dlc_t* dlc;       /* owned copy of the variant's DLC list */
    volatile int dlc_done;
    volatile long long agg_done;  /* bytes of fully finished files in this job */
    volatile long long agg_total; /* bytes still to download at job start */
    volatile int state;
    volatile long long got;
    volatile long long total;
    volatile int cancel;
    volatile int paused;
    char message[240];
    char error[240];
    long long started_ms;
    long long ended_ms;
    pthread_t thread;
    int thread_started;
    int thread_running;
} job_t;

#define MAX_JOBS 12
static job_t g_jobs[MAX_JOBS];
static pthread_mutex_t g_jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_job_seq = 0;

static job_t* job_by_id_locked(int id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static const char* job_state_name(int s) {
    switch (s) {
        case JS_QUEUED: return "queued";
        case JS_DOWNLOADING: return "downloading";
        case JS_RAP: return "rap";
        case JS_EXTRACT: return "extract";
        case JS_DONE: return "done";
        case JS_FAILED: return "failed";
        case JS_CANCELLED: return "cancelled";
        case JS_PAUSED: return "paused";
        default: return "idle";
    }
}

static int job_is_terminal(int s) { return s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED; }

static void job_set(job_t* j, int state, const char* msg) {
    pthread_mutex_lock(&g_jobs_lock);
    j->state = state;
    if (msg) snprintf(j->message, sizeof j->message, "%s", msg);
    pthread_mutex_unlock(&g_jobs_lock);
}

static void job_fail(job_t* j, const char* err) {
    pthread_mutex_lock(&g_jobs_lock);
    if (j->cancel) {
        j->state = JS_CANCELLED;
        snprintf(j->message, sizeof j->message, "Cancelled");
        if (err) snprintf(j->error, sizeof j->error, "%s", err);
    } else {
        j->state = JS_FAILED;
        snprintf(j->message, sizeof j->message, "Failed");
        snprintf(j->error, sizeof j->error, "%s", err ? err : "failed");
    }
    j->ended_ms = now_ms();
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: %s: %s", j->id, j->cancel ? "cancelled" : "failed", err ? err : "");
}

static void job_wait_if_paused(job_t* j) {
    if (!j->paused || j->cancel) return;
    pthread_mutex_lock(&g_jobs_lock);
    if (j->state == JS_DOWNLOADING) {
        j->state = JS_PAUSED;
        snprintf(j->message, sizeof j->message, "Paused");
    }
    pthread_mutex_unlock(&g_jobs_lock);
    while (j->paused && !j->cancel) usleep(120000);
    if (!j->cancel) {
        pthread_mutex_lock(&g_jobs_lock);
        if (j->state == JS_PAUSED) {
            j->state = JS_DOWNLOADING;
            snprintf(j->message, sizeof j->message, "Downloading...");
        }
        pthread_mutex_unlock(&g_jobs_lock);
    }
}

/* Sleep that stops early on cancel and blocks cleanly while the job is paused. */
static void job_sleep_ms(job_t* j, long long ms) {
    long long end = now_ms() + ms;
    while (!j->cancel && now_ms() < end) {
        if (j->paused) { job_wait_if_paused(j); continue; }
        usleep(200000);
    }
}

/* ------------------------------------------------------------------ package download (libcurl, resume) */

typedef struct {
    int fd;
    job_t* job;
    long long base;
    long long written;
    long long total;
    int truncate_on_200;
    int restarted;
    int write_errno;
    long long range_start;
    int range_start_known;
    int range_mismatch;
    long status;
    char ctype[128];
    char retry_after[24];
} dl_t;

static size_t dl_header(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    char line[1024];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        d->status = sp ? atol(sp + 1) : 0;
        if (d->status == 200 && d->base > 0 && !d->restarted) d->truncate_on_200 = 1;
        return len;
    }
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!strcasecmp(line, "Content-Type")) snprintf(d->ctype, sizeof d->ctype, "%s", val);
        else if (!strcasecmp(line, "Retry-After")) snprintf(d->retry_after, sizeof d->retry_after, "%s", val);
        else if (!strcasecmp(line, "Content-Range")) {
            const char* slash = strrchr(val, '/');
            if (slash && slash[1] && slash[1] != '*') {
                long long t = atoll(slash + 1);
                if (t > 0) { d->total = t; d->job->total = d->job->agg_done + t; }
            }
            if (!strncasecmp(val, "bytes ", 6)) {
                long long rs = atoll(val + 6);
                if (rs >= 0) { d->range_start = rs; d->range_start_known = 1; }
            }
        } else if (!strcasecmp(line, "Content-Length")) {
            long long cl = atoll(val);
            if (d->status == 200 && cl > 0 && d->total <= 0) { d->total = cl; d->job->total = d->job->agg_done + cl; }
        }
    }
    return len;
}

static size_t dl_write(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    if (d->job->cancel || d->job->paused) return 0;
    if (d->status != 200 && d->status != 206) return len;
    if (d->status == 206 && d->range_start_known && d->range_start != d->base) {
        d->range_mismatch = 1;
        return len;
    }
    if (d->truncate_on_200 && !d->restarted) {
        lseek(d->fd, 0, SEEK_SET);
        if (ftruncate(d->fd, 0) != 0) return 0;
        d->restarted = 1;
        d->base = 0;
        d->written = 0;
        d->job->got = 0;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(d->fd, data + off, len - off);
        if (w <= 0) {
            if (errno == EINTR) continue;
            d->write_errno = errno ? errno : EIO;
            return 0;
        }
        off += (size_t)w;
    }
    d->written += (long long)len;
    d->job->got = d->job->agg_done + d->base + d->written;
    return len;
}

static int dl_progress_cb(void* ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    dl_t* d = (dl_t*)ud;
    return (d->job->cancel || d->job->paused) ? 1 : 0;
}

/* a PS3 package starts with "\x7fPKG" */
static int pkg_magic_ok(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char b[4] = {0};
    ssize_t n = read(fd, b, 4);
    close(fd);
    return n == 4 && !memcmp(b, "\x7fPKG", 4);
}

/* Single-connection download (resumes with Range from the file size). Used for
   small packages and as the fallback when the server ignores Range. */
static int download_single_stream(job_t* j, const char* url, const char* part, long long expected, int check_magic,
                                  const char* referer, char* err, size_t errcap, int max_attempts) {
    int attempt = 0;
    int doh_tried = 0;
    int rl = 0;
    if (max_attempts < 1) max_attempts = 1;
    while (attempt < max_attempts) {
        if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            job_wait_if_paused(j);
            if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
            continue;
        }
        struct stat st;
        long long have = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
        if (check_magic && have > 0 && have < 4096 && !pkg_magic_ok(part)) {
            slog("job %d: discarded %lld-byte invalid partial file", j->id, have);
            unlink(part);
            have = 0;
        }
        if (expected > 0 && have > expected) { unlink(part); have = 0; }
        if (expected > 0 && have == expected) {
            if (!check_magic || pkg_magic_ok(part)) {
                j->got = j->agg_done + have;
                j->total = j->agg_done + expected;
                return 0;
            }
            unlink(part);
            have = 0;
        }

        int fd = open(part, have > 0 ? O_WRONLY | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) { snprintf(err, errcap, "cannot write download file (%d)", errno); return -1; }
        dl_t d;
        memset(&d, 0, sizeof d);
        d.fd = fd;
        d.job = j;
        d.base = have;
        d.total = expected > 0 ? expected : -1;
        if (expected > 0) j->total = j->agg_done + expected;
        j->got = j->agg_done + have;
        CURL* c = curl_new();
        if (!c) { close(fd); snprintf(err, errcap, "curl init failed"); return -1; }
        curl_common(c, 0);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, dl_header);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &d);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, dl_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dl_progress_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &d);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 512L * 1024L); /* fewer read/write syscalls on the console */
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, NULL);    /* raw bytes: no gzip transfer-encoding mismatch */
        char curl_err[CURL_ERROR_SIZE];
        curl_err[0] = 0;
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, curl_err);
        struct curl_slist* headers = NULL;
        headers = curl_slist_append(headers, "Accept: */*");
        headers = curl_slist_append(headers, ACCEPT_LANG_HDR);
        if (referer && referer[0]) {
            /* vimm's dl3 host refuses requests without the vault page as Referer */
            char refhdr[700];
            snprintf(refhdr, sizeof refhdr, "Referer: %s", referer);
            headers = curl_slist_append(headers, refhdr);
        }
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        if (have > 0) {
            char rng[64];
            snprintf(rng, sizeof rng, "%lld-", have);
            curl_easy_setopt(c, CURLOPT_RANGE, rng);
        }
        /* The console resolver cannot resolve Sony's CDN/GitHub, so resolve
           through DoH from the very first attempt (cached after the first hit). */
        struct curl_slist* pin = doh_pin(url, &(int){0});
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        CURLcode rc = curl_easy_perform(c);
        if (pin) curl_slist_free_all(pin);
        long status = d.status;
        curl_slist_free_all(headers);
        curl_dispose(c);
        close(fd);
        if (doh_tried && (rc == CURLE_COULDNT_CONNECT || rc == CURLE_OPERATION_TIMEDOUT ||
                          rc == CURLE_RECV_ERROR || rc == CURLE_PARTIAL_FILE || rc == CURLE_GOT_NOTHING)) {
            /* the pinned DoH address may have gone stale (CDN rotates / network changed):
               drop it so the next attempt re-resolves instead of hitting the same dead IP */
            char host[128];
            if (dl_url_host(url, host, sizeof host)) dns_cache_forget(host);
        }
        if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            slog("job %d: paused at %lld bytes", j->id, j->got);
            job_wait_if_paused(j);
            continue;
        }
        if (d.write_errno == ENOSPC || d.write_errno == EDQUOT) {
            snprintf(err, errcap, "not enough free space on the console");
            return -1;
        }
        if (d.range_mismatch) {
            slog("job %d: Range %lld- answered with a different start - restarting", j->id, d.base);
            unlink(part);
            attempt++;
            usleep(500000);
            continue;
        }
        if (rc == CURLE_OK && (status == 200 || status == 206 || status == 416)) {
            long long size = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
            long long expect = d.total > 0 ? d.total : expected;
            if (status == 416 && expect > 0 && size >= expect) { /* already complete */ }
            else if (status != 416 && d.ctype[0] &&
                (contains_ci(d.ctype, "text/html") || contains_ci(d.ctype, "application/xhtml") ||
                 contains_ci(d.ctype, "application/json") || contains_ci(d.ctype, "text/plain") ||
                 contains_ci(d.ctype, "xml"))) {
                slog("job %d: server sent a web page (type=%s) url=%.120s", j->id, d.ctype, url);
                unlink(part);
                snprintf(err, errcap, "the server sent a web page instead of the game package");
                attempt++;
                usleep(700000);
                continue;
            } else if (expect > 0 && size != expect) {
                slog("job %d: downloaded size %lld does not match expected %lld - discarding", j->id, size, expect);
                unlink(part);
                snprintf(err, errcap, "size mismatch (%lld / %lld)", size, expect);
                usleep(800000);
                attempt++;
                continue;
            }
            if (d.total > 0) j->total = j->agg_done + d.total;
            if (size) j->got = j->agg_done + size;
            if (check_magic && !pkg_magic_ok(part)) {
                long long sz = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
                slog("job %d: downloaded file is not a PS3 PKG (%lld bytes)", j->id, sz);
                unlink(part);
                snprintf(err, errcap, "downloaded file is not a PS3 package");
                attempt++;
                usleep(700000);
                continue;
            }
            return 0;
        }
        if (status == 429) {
            /* vimm's dl3 and filecrt (ps3-roms) rate limit hard; the old 2/4/7 s
               retries burned all 8 attempts inside a minute. Honour Retry-After
               (or back off 15/30/60 s) and keep the job alive while waiting. */
            rl++;
            snprintf(err, errcap, "rate limited by the download host (HTTP 429)");
            if (rl > 8) return -1;
            long long wait = 15;
            int ra = atoi(d.retry_after);
            if (ra > 0) wait = ra > 180 ? 180 : ra;
            else wait = rl == 1 ? 15 : rl == 2 ? 30 : 60;
            slog("job %d: download host rate limited (HTTP 429) - waiting %llds (retry %d)", j->id, wait, rl);
            job_sleep_ms(j, wait * 1000);
            if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
            continue;
        }
        if (status == 404 || status == 403 || status == 410) {
            /* a permanent "not here": another attempt just wastes time */
            snprintf(err, errcap, "download failed: HTTP %ld", status);
            return -1;
        }
        if (!doh_tried && rc == CURLE_COULDNT_RESOLVE_HOST) {
            slog("job %d: console DNS failed for the download host - retrying pinned to DoH addresses", j->id);
            doh_tried = 1;
            usleep(200000);
            continue;
        }
        slog("job %d: download attempt %d failed rc=%d (%s) status=%ld err=%s", j->id, attempt + 1, (int)rc,
             curl_easy_strerror(rc), status, curl_err[0] ? curl_err : "-");
        snprintf(err, errcap, "download failed: %s (HTTP %ld)%s%s", curl_easy_strerror(rc), status,
                 curl_err[0] ? " - " : "", curl_err[0] ? curl_err : "");
        attempt++;
        if (attempt == 1) usleep(2000000);
        else if (attempt == 2) usleep(4000000);
        else usleep(7000000);
    }
    snprintf(err, errcap, "%s", err[0] ? err : "download failed");
    return -1;
}

/* ---- parallel range download -------------------------------------------------
   Sony's CDN only gives a single TCP stream from the console ~1-4 MB/s (the
   same URL runs at 20+ MB/s from a PC), so a package is split into up to
   DL_SEGS ranged segments fetched by parallel curl handles into the same file
   with pwrite(). Segment offsets are persisted in <part>.segs so a paused job
   or a restarted service resumes where it stopped. A server that ignores
   Range (HTTP 200 instead of 206) makes the caller fall back to the classic
   single-stream downloader. */

#define DL_SEGS 8
#define DL_SEG_MIN_FILE (8LL * 1024 * 1024) /* smaller packages stay single-stream */
#define DL_SEG_MIN_LEN (1LL * 1024 * 1024)

typedef struct {
    long long start, end; /* inclusive byte range */
    long long pos;        /* next byte offset to fetch */
} seg_range_t;

typedef struct {
    job_t* j;
    volatile long long done;
    volatile int abort;
    volatile int fatal;
    volatile int no_range;
    char fatal_err[240];
} dl_shared_t;

typedef struct {
    dl_shared_t* sh;
    int fd;
    const char* url;
    long long file_off; /* absolute offset of this span in the output file */
    long long start, end;
    volatile long long pos;
    long long req_pos;
    long long agg_done;
    long long base_have;
    long status;
    long long range_start;
    int range_start_known;
    int range_mismatch;
    char ctype[128];
    volatile int running;
} dl_seg_t;

static int seg_state_read(const char* path, long long total, long long* have_out, seg_range_t* segs, int* n_out) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    int ver = 0;
    long long st_total = 0, st_have = -1;
    if (!fgets(line, sizeof line, f)) { fclose(f); return -1; }
    if (sscanf(line, "v%d %lld %lld", &ver, &st_total, &st_have) != 3 || ver != 1 || st_total != total || st_have < 0 ||
        st_have > total) {
        fclose(f);
        return -1;
    }
    int n = 0;
    long long expect = st_have;
    while (n < DL_SEGS && fgets(line, sizeof line, f)) {
        long long a = 0, b = 0, c = 0;
        if (sscanf(line, "%lld %lld %lld", &a, &b, &c) != 3) { fclose(f); return -1; }
        if (a != expect || b < a || b >= total || c < a || c > b + 1) { fclose(f); return -1; }
        segs[n].start = a;
        segs[n].end = b;
        segs[n].pos = c;
        expect = b + 1;
        n++;
    }
    fclose(f);
    if (n <= 0 || expect != total) return -1;
    *have_out = st_have;
    *n_out = n;
    return 0;
}

static int seg_state_write(const char* path, long long total, long long have, const seg_range_t* segs, int n) {
    char tmp[1000];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)(getpid() & 0xffff));
    FILE* f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "v1 %lld %lld\n", total, have);
    for (int i = 0; i < n; i++) fprintf(f, "%lld %lld %lld\n", segs[i].start, segs[i].end, segs[i].pos);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (rename(tmp, path) != 0) {
        unlink(path);
        if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    }
    return 0;
}

static size_t seg_header_cb(char* data, size_t size, size_t n, void* ud) {
    dl_seg_t* s = (dl_seg_t*)ud;
    size_t len = size * n;
    char line[1024];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        s->status = sp ? atol(sp + 1) : 0;
        s->range_start = -1;
        s->range_start_known = 0;
        return len;
    }
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!strcasecmp(line, "Content-Type")) snprintf(s->ctype, sizeof s->ctype, "%s", val);
        else if (!strcasecmp(line, "Content-Range")) {
            if (!strncasecmp(val, "bytes ", 6)) {
                long long rs = atoll(val + 6);
                if (rs >= 0) { s->range_start = rs; s->range_start_known = 1; }
            }
        }
    }
    return len;
}

static size_t seg_write_cb(char* data, size_t size, size_t n, void* ud) {
    dl_seg_t* s = (dl_seg_t*)ud;
    dl_shared_t* sh = s->sh;
    job_t* j = sh->j;
    size_t len = size * n;
    if (j->cancel || j->paused || sh->abort) return 0;
    if (s->status != 206) return len; /* the worker decides after curl_easy_perform */
    if (!s->range_start_known || s->range_start != s->req_pos) {
        s->range_mismatch = 1;
        return 0;
    }
    long long avail = s->end - s->pos + 1;
    if (avail <= 0 || (long long)len > avail) {
        /* the server sent bytes outside the requested segment - never let it
           spill into the neighbouring segment's range */
        s->range_mismatch = 1;
        return 0;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = pwrite(s->fd, data + off, len - off, (off_t)(s->file_off + s->pos + (long long)off));
        if (w <= 0) {
            if (errno == EINTR) continue;
            int e = errno ? errno : EIO;
            sh->abort = 1;
            __sync_bool_compare_and_swap(&sh->fatal, 0, 1);
            snprintf(sh->fatal_err, sizeof sh->fatal_err, "%s (%d)",
                     (e == ENOSPC || e == EDQUOT) ? "not enough free space on the console"
                                                  : "write to the download file failed", e);
            return 0;
        }
        off += (size_t)w;
    }
    s->pos += (long long)len;
    long long d = __sync_add_and_fetch(&sh->done, (long long)len);
    j->got = s->agg_done + s->base_have + d;
    return len;
}

static int seg_progress_cb(void* ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    dl_seg_t* s = (dl_seg_t*)ud;
    return (s->sh->j->cancel || s->sh->j->paused || s->sh->abort) ? 1 : 0;
}

static void* seg_worker(void* arg) {
    dl_seg_t* s = (dl_seg_t*)arg;
    dl_shared_t* sh = s->sh;
    job_t* j = sh->j;
    char host[128] = {0};
    int has_host = dl_url_host(s->url, host, sizeof host);
    int fails = 0;
    int rl = 0;
    while (s->pos <= s->end && !j->cancel && !j->paused && !sh->abort && !sh->no_range) {
        s->req_pos = s->pos;
        CURL* c = curl_new();
        if (!c) {
            sh->abort = 1;
            __sync_bool_compare_and_swap(&sh->fatal, 0, 1);
            snprintf(sh->fatal_err, sizeof sh->fatal_err, "curl init failed");
            break;
        }
        curl_common(c, 0);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(c, CURLOPT_URL, s->url);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, seg_header_cb);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, s);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, seg_write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, s);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, seg_progress_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, s);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 512L * 1024L);
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, NULL);
        char curl_err[CURL_ERROR_SIZE];
        curl_err[0] = 0;
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, curl_err);
        struct curl_slist* headers = NULL;
        headers = curl_slist_append(headers, "Accept: */*");
        headers = curl_slist_append(headers, ACCEPT_LANG_HDR);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        char rng[64];
        snprintf(rng, sizeof rng, "%lld-%lld", s->pos, s->end);
        curl_easy_setopt(c, CURLOPT_RANGE, rng);
        struct curl_slist* pin = doh_pin(s->url, &(int){0});
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        s->status = 0;
        s->ctype[0] = 0;
        s->range_start_known = 0;
        s->range_mismatch = 0;
        long long before = s->pos;
        CURLcode rc = curl_easy_perform(c);
        if (pin) curl_slist_free_all(pin);
        curl_slist_free_all(headers);
        curl_dispose(c);

        if (j->cancel || j->paused || sh->abort) break;
        if (s->status == 200) { sh->no_range = 1; break; }
        if (s->range_mismatch) { sh->no_range = 1; break; }
        if (rc == CURLE_OK && s->status == 206) {
            if (s->pos > s->end) break; /* segment complete */
            if (s->pos > before) { fails = 0; continue; } /* short 206: fetch the rest */
        }
        if (s->status == 416) {
            /* Range refused by the edge/proxy (v0.3.20 report: every segment
               of NPUB31364 got 416 while a plain GET works). Let the caller
               fall back to a single connection instead of failing 8 times. */
            sh->no_range = 1;
            break;
        }
        if (s->status == 403 || s->status == 404 || s->status == 410) {
            sh->abort = 1;
            __sync_bool_compare_and_swap(&sh->fatal, 0, 1);
            snprintf(sh->fatal_err, sizeof sh->fatal_err, "download host returned HTTP %ld", s->status);
            break;
        }
        if (s->status == 429) {
            rl++;
            if (rl > 6) {
                sh->abort = 1;
                __sync_bool_compare_and_swap(&sh->fatal, 0, 1);
                snprintf(sh->fatal_err, sizeof sh->fatal_err, "download host is rate limiting (HTTP 429)");
                break;
            }
            long long w = rl == 1 ? 10 : rl == 2 ? 20 : rl == 3 ? 40 : 60;
            for (long long k = 0; k < w * 5 && !j->cancel && !j->paused && !sh->abort; k++) usleep(200000);
            continue;
        }
        if (s->ctype[0] && (contains_ci(s->ctype, "text/html") || contains_ci(s->ctype, "application/xhtml") ||
                            contains_ci(s->ctype, "application/json") || contains_ci(s->ctype, "text/plain"))) {
            sh->abort = 1;
            __sync_bool_compare_and_swap(&sh->fatal, 0, 1);
            snprintf(sh->fatal_err, sizeof sh->fatal_err, "the server sent a web page instead of the game package");
            break;
        }
        fails++;
        if (fails >= 6) {
            sh->abort = 1;
            __sync_bool_compare_and_swap(&sh->fatal, 0, 1);
            snprintf(sh->fatal_err, sizeof sh->fatal_err, "download failed: %s (HTTP %ld)%s%s", curl_easy_strerror(rc),
                     s->status, curl_err[0] ? " - " : "", curl_err[0] ? curl_err : "");
            break;
        }
        if (fails >= 2 && has_host) dns_cache_forget(host); /* re-resolve a stale pinned CDN address */
        usleep(fails == 1 ? 500000 : fails == 2 ? 1500000 : 3000000);
    }
    s->running = 0;
    return NULL;
}

/* One parallel pass. Returns 0 complete, -1 failed, -2 Range unsupported, -3 paused/cancelled. */
static int download_segmented_once(job_t* j, const char* url, const char* part, long long total, long long have,
                                   const char* state_path, long long file_off, long long progress_base,
                                   long long bar_total, int preserve_file, char* err, size_t errcap) {
    seg_range_t init[DL_SEGS];
    int nseg = 0;
    long long st_have = 0;
    int resumed = 0;
    if (seg_state_read(state_path, total, &st_have, init, &nseg) == 0) {
        have = st_have;
        resumed = 1;
    } else {
        long long rem = total - have;
        if (rem <= 0) return 0;
        nseg = DL_SEGS;
        if (rem < DL_SEG_MIN_LEN * DL_SEGS) nseg = (int)(rem / DL_SEG_MIN_LEN);
        if (nseg < 1) nseg = 1;
        long long base = rem / nseg, extra = rem % nseg, off = have;
        for (int i = 0; i < nseg; i++) {
            long long len = base + (i < extra ? 1 : 0);
            init[i].start = off;
            init[i].end = off + len - 1;
            init[i].pos = off;
            off += len;
        }
    }
    long long done0 = 0;
    for (int i = 0; i < nseg; i++) done0 += init[i].pos - init[i].start;
    long long prog = progress_base >= 0 ? progress_base : have;
    if (resumed)
        slog("job %d: resuming %d parallel segments (%lld of %lld bytes done)", j->id, nseg, have + done0, total);
    else
        slog("job %d: parallel download: %d connections, %lld bytes in %d segments", j->id, nseg, total - have, nseg);

    /* Never truncate a part file we are resuming into (a resumed segment set
       starts at have=0 but [0,total) is already on disk). A span of a split
       package (preserve_file) lives inside a larger pre-sized file. */
    int flags = (preserve_file || resumed || have > 0) ? (O_WRONLY | O_CREAT) : (O_WRONLY | O_CREAT | O_TRUNC);
    int fd = open(part, flags, 0666);
    if (fd < 0) {
        snprintf(err, errcap, "cannot write download file (%d)", errno);
        return -1;
    }
    if (!preserve_file && ftruncate(fd, total) != 0) { /* best effort: the last pwrite grows the file anyway */ }

    dl_shared_t sh;
    memset(&sh, 0, sizeof sh);
    sh.j = j;
    sh.done = done0;
    j->total = j->agg_done + (bar_total > 0 ? bar_total : total);
    j->got = j->agg_done + prog + done0;

    dl_seg_t sd[DL_SEGS];
    pthread_t th[DL_SEGS];
    memset(sd, 0, sizeof sd);
    /* warm the DoH cache so the workers do not each run their own lookup */
    { struct curl_slist* p = doh_pin(url, &(int){0}); if (p) curl_slist_free_all(p); }

    int created = 0;
    for (int i = 0; i < nseg; i++) {
        sd[i].sh = &sh;
        sd[i].fd = fd;
        sd[i].url = url;
        sd[i].file_off = file_off;
        sd[i].start = init[i].start;
        sd[i].end = init[i].end;
        sd[i].pos = init[i].pos;
        sd[i].agg_done = j->agg_done;
        sd[i].base_have = prog;
        sd[i].running = 1;
        if (pthread_create(&th[i], NULL, seg_worker, &sd[i]) != 0) {
            sd[i].running = 0;
            sh.abort = 1;
            __sync_bool_compare_and_swap(&sh.fatal, 0, 1);
            snprintf(sh.fatal_err, sizeof sh.fatal_err, "could not start a download thread");
            break;
        }
        created++;
    }

    long long last_state = 0;
    for (;;) {
        int alive = 0;
        for (int i = 0; i < nseg; i++)
            if (sd[i].running) alive++;
        if (!alive) break;
        if (j->cancel || j->paused) sh.abort = 1;
        long long now = now_ms();
        if (now - last_state >= 1500 || j->paused || j->cancel) {
            last_state = now;
            seg_range_t snap[DL_SEGS];
            for (int i = 0; i < nseg; i++) {
                snap[i].start = sd[i].start;
                snap[i].end = sd[i].end;
                snap[i].pos = sd[i].pos;
            }
            seg_state_write(state_path, total, have, snap, nseg);
        }
        usleep(100000);
    }
    for (int i = 0; i < created; i++) pthread_join(th[i], NULL);

    seg_range_t snap[DL_SEGS];
    for (int i = 0; i < nseg; i++) {
        snap[i].start = sd[i].start;
        snap[i].end = sd[i].end;
        snap[i].pos = sd[i].pos;
    }
    seg_state_write(state_path, total, have, snap, nseg);
    close(fd);

    if (j->cancel || j->paused) return -3;
    if (sh.no_range) return -2;
    if (sh.fatal) {
        snprintf(err, errcap, "%s", sh.fatal_err[0] ? sh.fatal_err : "download failed");
        return -1;
    }
    for (int i = 0; i < nseg; i++) {
        if (sd[i].pos <= sd[i].end) {
            snprintf(err, errcap, "download segment incomplete");
            return -1;
        }
    }
    unlink(state_path);
    return 0;
}

/* ---- generic parallel download for disc files / mirrors --------------------- */

typedef struct {
    long status;
    long long total;
} probe_t;

static size_t probe_header_cb(char* data, size_t size, size_t n, void* ud) {
    probe_t* p = (probe_t*)ud;
    size_t len = size * n;
    char line[512];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        p->status = sp ? atol(sp + 1) : 0;
    } else if (!strncasecmp(line, "Content-Range:", 14)) {
        const char* slash = strrchr(line, '/');
        if (slash && slash[1] && slash[1] != '*') {
            long long t = atoll(slash + 1);
            if (t > 0) p->total = t;
        }
    } else if (!strncasecmp(line, "Content-Length:", 15) && p->status == 200) {
        long long t = atoll(line + 15);
        if (t > 0) p->total = t;
    }
    return len;
}

static size_t probe_discard_cb(char* d, size_t a, size_t b, void* u) {
    (void)d;
    (void)u;
    return a * b;
}

/* Probe the total size of a URL with a 1-byte ranged GET (hosts that refuse
   HEAD still answer this). Returns 0 when the size cannot be determined. */
static long long dl_probe_total(const char* url) {
    CURL* c = curl_new();
    if (!c) return 0;
    curl_common(c, 20);
    curl_easy_setopt(c, CURLOPT_URL, url);
    probe_t p;
    memset(&p, 0, sizeof p);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, probe_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &p);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, probe_discard_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, NULL);
    curl_easy_setopt(c, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, NULL);
    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: */*");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    struct curl_slist* pin = doh_pin(url, &(int){0});
    if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
    CURLcode rc = curl_easy_perform(c);
    if (pin) curl_slist_free_all(pin);
    curl_slist_free_all(headers);
    curl_dispose(c);
    if (rc != CURLE_OK) return 0;
    if (p.status != 206 && p.status != 200) return 0;
    return p.total > 0 ? p.total : 0;
}

/* Download a disc archive / disc image / PSN package with resume: probes the
   size, then uses the parallel range downloader (8 connections) when the host
   supports Range and the file is large enough; falls back to the classic
   single-stream downloader otherwise. This is what makes the mirror downloads
   (CHD Station, romsfun, romspedia) and PSN Classic packages several times
   faster - they used to be a single TCP stream. */
static int download_disc_to_part(job_t* j, const char* url, const char* part, const char* referer,
                                 int max_attempts, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    int use_seg = (referer == NULL || referer[0] == 0);
    long long total = 0;
    if (use_seg) {
        total = dl_probe_total(url);
        if (total < DL_SEG_MIN_FILE) total = 0; /* small / unknown: single stream */
    }
    if (!total) return download_single_stream(j, url, part, 0, 0, referer, err, errcap, max_attempts);

    char state_path[900];
    snprintf(state_path, sizeof state_path, "%s.segs", part);
    if (max_attempts < 1) max_attempts = 1;
    int attempt = 0;
    while (attempt < max_attempts) {
        if (j->cancel) { unlink(part); unlink(state_path); snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            job_wait_if_paused(j);
            if (j->cancel) { unlink(part); unlink(state_path); snprintf(err, errcap, "cancelled"); return -1; }
            continue;
        }
        struct stat st;
        long long file_sz = (stat(part, &st) == 0) ? (long long)st.st_size : -1;
        long long have = 0;
        long long st_have = 0;
        seg_range_t tmpsegs[DL_SEGS];
        int ntmp = 0;
        if (seg_state_read(state_path, total, &st_have, tmpsegs, &ntmp) == 0 && file_sz == total) {
            /* resume the saved segment state */
        } else {
            unlink(state_path);
            have = file_sz > 0 ? file_sz : 0;
            if (have > total) { unlink(part); have = 0; }
            if (have == total) {
                j->got = j->agg_done + have;
                j->total = j->agg_done + have;
                return 0;
            }
        }
        int rc = download_segmented_once(j, url, part, total, have, state_path, 0, -1, 0, 0, err, errcap);
        if (rc == 0) {
            unlink(state_path);
            j->got = j->agg_done + total;
            j->total = j->agg_done + total;
            return 0;
        }
        if (rc == -3) continue; /* paused / cancelled: handled at the top */
        if (rc == -2) {
            slog("job %d: parallel ranges unavailable - falling back to a single connection", j->id);
            unlink(state_path);
            unlink(part);
            return download_single_stream(j, url, part, total, 0, referer, err, errcap, max_attempts);
        }
        if (j->cancel) { unlink(part); unlink(state_path); snprintf(err, errcap, "cancelled"); return -1; }
        slog("job %d: parallel download attempt %d failed: %s", j->id, attempt + 1, err);
        attempt++;
        if (attempt < max_attempts) usleep(attempt == 1 ? 2000000 : attempt == 2 ? 4000000 : 7000000);
    }
    unlink(state_path);
    unlink(part);
    if (!err[0]) snprintf(err, errcap, "download failed");
    return -1;
}

/* ---- split packages (hfs_manifest XML) --------------------------------------
   Some PS3 PSN packages are stored on Sony's CDN as several ~4.5 GB piece files
   described by a <name>.pkg.xml manifest (file_size + <pieces index=... url=...
   file_size=.../>). The flat games.tsv links those manifests directly, so the
   catalogue URL points at the small XML file instead of a package. We fetch the
   manifest, download each piece (parallel ranges into the final file at its
   absolute offset) and mark finished pieces so a restart resumes at the next
   piece instead of starting the 20-40 GB file again. */

#define DL_MAX_PIECES 32

typedef struct {
    char url[400];
    long long size;
    int index;
} dl_piece_t;

static int is_manifest_url(const char* url) {
    if (!url) return 0;
    const char* q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    return len > 4 && !strncasecmp(url + len - 4, ".xml", 4);
}

static int man_attr(const char* tag, const char* key, char* out, size_t cap) {
    char pat[48];
    snprintf(pat, sizeof pat, "%s=\"", key);
    const char* p = strstr(tag, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t n = 0;
    while (p[n] && p[n] != '"' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = 0;
    return p[n] == '"' && n > 0;
}

static int manifest_parse(const char* xml, dl_piece_t* pieces, int max_pieces, long long* total_out, char* err,
                          size_t errcap) {
    const char* fs = strstr(xml, "<file_size>");
    long long file_size = fs ? atoll(fs + strlen("<file_size>")) : 0;
    int n = 0;
    const char* p = xml;
    while (n < max_pieces && (p = strstr(p, "<pieces")) != NULL) {
        const char* end = strchr(p, '>');
        if (!end) break;
        size_t tl = (size_t)(end - p);
        if (tl >= 900) tl = 900;
        char tag[1024];
        memcpy(tag, p, tl);
        tag[tl] = 0;
        char url[400] = "", szs[32] = "", idxs[16] = "";
        if (man_attr(tag, "url", url, sizeof url) && man_attr(tag, "file_size", szs, sizeof szs)) {
            long long sz = atoll(szs);
            int idx = man_attr(tag, "index", idxs, sizeof idxs) ? atoi(idxs) : n;
            if (sz > 0 && url[0]) {
                snprintf(pieces[n].url, sizeof pieces[n].url, "%s", url);
                pieces[n].size = sz;
                pieces[n].index = idx;
                n++;
            }
        }
        p = end + 1;
    }
    if (n <= 0) {
        snprintf(err, errcap, "package manifest has no downloadable parts");
        return -1;
    }
    for (int i = 1; i < n; i++) {
        dl_piece_t t = pieces[i];
        int k = i - 1;
        while (k >= 0 && pieces[k].index > t.index) {
            pieces[k + 1] = pieces[k];
            k--;
        }
        pieces[k + 1] = t;
    }
    long long sum = 0;
    for (int i = 0; i < n; i++) {
        if (pieces[i].index != i) {
            snprintf(err, errcap, "package manifest part indexes are incomplete");
            return -1;
        }
        sum += pieces[i].size;
    }
    if (file_size > 0 && file_size != sum) {
        snprintf(err, errcap, "package manifest size mismatch (%lld / %lld)", sum, file_size);
        return -1;
    }
    *total_out = sum;
    return n;
}

static void manifest_cleanup(const char* part, int npieces, int rm_part) {
    char p[1024];
    if (rm_part) unlink(part);
    for (int i = 0; i < npieces; i++) {
        snprintf(p, sizeof p, "%s.p%d.segs", part, i);
        unlink(p);
        snprintf(p, sizeof p, "%s.p%d.ok", part, i);
        unlink(p);
        snprintf(p, sizeof p, "%s.p%d.tmp", part, i);
        unlink(p);
    }
}

/* Copy a fully downloaded single-connection piece temp file into the package
   at `off` (only used when the CDN ignores Range for a piece URL). */
static int manifest_copy_piece(const char* tmp, const char* part, long long off, char* err, size_t errcap) {
    int src = open(tmp, O_RDONLY);
    int dst = open(part, O_WRONLY | O_CREAT, 0666);
    if (src < 0 || dst < 0) {
        if (src >= 0) close(src);
        if (dst >= 0) close(dst);
        snprintf(err, errcap, "cannot write package file (%d)", errno);
        return -1;
    }
    char* buf = malloc(1 << 20);
    if (!buf) {
        close(src);
        close(dst);
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    int bad = 0;
    long long woff = off;
    ssize_t r;
    while (!bad && (r = read(src, buf, 1 << 20)) > 0) {
        ssize_t done = 0;
        while (done < r) {
            ssize_t w = pwrite(dst, buf + done, (size_t)(r - done), (off_t)(woff + done));
            if (w <= 0) {
                if (errno == EINTR) continue;
                bad = 1;
                break;
            }
            done += w;
        }
        woff += r;
    }
    free(buf);
    close(src);
    if (close(dst) != 0) bad = 1;
    if (bad) {
        snprintf(err, errcap, "copying split package part failed (%d)", errno);
        return -1;
    }
    return 0;
}

static int download_manifest_pkg(job_t* j, const char* manifest_url, const char* part, long long expected, char* err,
                                 size_t errcap) {
    dl_piece_t pieces[DL_MAX_PIECES];
    int npieces = 0;
    long long total = 0;
    int attempt = 0;
    int parsed = 0;
    while (attempt < 8) {
        if (j->cancel) {
            manifest_cleanup(part, npieces, 1);
            snprintf(err, errcap, "cancelled");
            return -1;
        }
        if (j->paused) {
            job_wait_if_paused(j);
            if (j->cancel) {
                manifest_cleanup(part, npieces, 1);
                snprintf(err, errcap, "cancelled");
                return -1;
            }
            continue;
        }
        if (!parsed) {
            membuf_t m;
            membuf_init(&m, 256 * 1024);
            long st = 0;
            int grc = http_get_mem(manifest_url, &m, &st, 20);
            if (grc != 0 || !m.data || m.len == 0) {
                membuf_free(&m);
                snprintf(err, errcap, "cannot fetch split package manifest (HTTP %ld)", st);
                slog("job %d: split package manifest fetch failed (HTTP %ld) - retrying", j->id, st);
                attempt++;
                if (attempt == 1) usleep(2000000);
                else if (attempt == 2) usleep(4000000);
                else usleep(7000000);
                continue;
            }
            npieces = manifest_parse(m.data, pieces, DL_MAX_PIECES, &total, err, errcap);
            membuf_free(&m);
            if (npieces <= 0) {
                slog("job %d: split package manifest error: %s", j->id, err);
                return -1;
            }
            parsed = 1;
            if (expected > 0 && total != expected) {
                slog("job %d: split package manifest total %lld differs from catalogue size %lld - using manifest",
                     j->id, total, expected);
            }
            slog("job %d: split package manifest: %d parts, %lld bytes", j->id, npieces, total);
        }

        struct stat pst;
        long long psz = (stat(part, &pst) == 0) ? (long long)pst.st_size : -1;
        if (psz != total) {
            if (psz > 0) slog("job %d: discarding incomplete split package partial (%lld bytes)", j->id, psz);
            manifest_cleanup(part, npieces, 1);
            int nfd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (nfd < 0) {
                snprintf(err, errcap, "cannot write download file (%d)", errno);
                return -1;
            }
            if (ftruncate(nfd, total) != 0) { /* best effort: pwrite grows the file anyway */ }
            close(nfd);
            psz = total;
        }

        int failed = 0;
        long long off = 0;
        for (int i = 0; i < npieces; i++) {
            char mark[1024], spath[1024];
            snprintf(mark, sizeof mark, "%s.p%d.ok", part, i);
            snprintf(spath, sizeof spath, "%s.p%d.segs", part, i);
            if (access(mark, F_OK) == 0) {
                off += pieces[i].size;
                continue;
            }
            while (j->paused && !j->cancel) job_wait_if_paused(j);
            if (j->cancel) {
                manifest_cleanup(part, npieces, 1);
                snprintf(err, errcap, "cancelled");
                return -1;
            }
            char perr[300] = {0};
            int prc;
            for (;;) {
                perr[0] = 0;
                prc = download_segmented_once(j, pieces[i].url, part, pieces[i].size, 0, spath, off, off, total, 1,
                                              perr, sizeof perr);
                if (prc == -3) {
                    if (j->cancel) {
                        manifest_cleanup(part, npieces, 1);
                        snprintf(err, errcap, "cancelled");
                        return -1;
                    }
                    job_wait_if_paused(j);
                    continue;
                }
                if (prc == -2) {
                    slog("job %d: split part %d/%d has no Range support - using a single connection", j->id, i + 1,
                         npieces);
                    char tmpp[1024];
                    snprintf(tmpp, sizeof tmpp, "%s.p%d.tmp", part, i);
                    unlink(tmpp);
                    prc = download_single_stream(j, pieces[i].url, tmpp, pieces[i].size, 0, NULL, perr, sizeof perr, 8);
                    if (prc == 0) prc = manifest_copy_piece(tmpp, part, off, perr, sizeof perr);
                    if (prc == 0) unlink(tmpp);
                }
                break;
            }
            if (prc != 0) {
                snprintf(err, errcap, "%s", perr[0] ? perr : "download failed");
                slog("job %d: split part %d/%d failed: %s", j->id, i + 1, npieces, err);
                failed = 1;
                break;
            }
            FILE* mf = fopen(mark, "w");
            if (mf) {
                fputs("ok\n", mf);
                fclose(mf);
            }
            unlink(spath);
            off += pieces[i].size;
            slog("job %d: split part %d/%d done (%lld bytes)", j->id, i + 1, npieces, pieces[i].size);
        }
        if (failed) {
            attempt++;
            if (attempt == 1) usleep(2000000);
            else if (attempt == 2) usleep(4000000);
            else usleep(7000000);
            continue;
        }
        struct stat fst;
        long long fsz = (stat(part, &fst) == 0) ? (long long)fst.st_size : -1;
        if (fsz != total) {
            snprintf(err, errcap, "size mismatch (%lld / %lld)", fsz, total);
            attempt++;
            continue;
        }
        manifest_cleanup(part, npieces, 0);
        j->got = j->agg_done + total;
        j->total = j->agg_done + total;
        return 0;
    }
    if (!err[0]) snprintf(err, errcap, "download failed");
    return -1;
}

/* Downloads url into part_path (resumes, parallel for large packages).
   Returns 0 when the complete file is at part_path. */
static int download_pkg_to_part(job_t* j, const char* url, const char* part, long long expected, char* err, size_t errcap) {
    if (is_manifest_url(url)) return download_manifest_pkg(j, url, part, expected, err, errcap);
    if (expected < DL_SEG_MIN_FILE) return download_single_stream(j, url, part, expected, 1, NULL, err, errcap, 8);
    char state_path[900];
    snprintf(state_path, sizeof state_path, "%s.segs", part);
    int attempt = 0;
    while (attempt < 8) {
        if (j->cancel) {
            unlink(part);
            unlink(state_path);
            snprintf(err, errcap, "cancelled");
            return -1;
        }
        if (j->paused) {
            job_wait_if_paused(j);
            if (j->cancel) {
                unlink(part);
                unlink(state_path);
                snprintf(err, errcap, "cancelled");
                return -1;
            }
            continue;
        }
        struct stat st;
        long long file_sz = (stat(part, &st) == 0) ? (long long)st.st_size : -1;
        long long have = 0;
        long long st_have = 0;
        seg_range_t tmpsegs[DL_SEGS];
        int ntmp = 0;
        if (seg_state_read(state_path, expected, &st_have, tmpsegs, &ntmp) == 0 && file_sz == expected) {
            /* a segmented partial is on disk - download_segmented_once resumes it */
        } else {
            unlink(state_path);
            have = file_sz > 0 ? file_sz : 0;
            if (have > 0 && have < 4096 && !pkg_magic_ok(part)) {
                slog("job %d: discarded %lld-byte invalid partial file", j->id, have);
                unlink(part);
                have = 0;
            }
            if (have > expected) {
                unlink(part);
                have = 0;
            }
            if (have == expected) {
                if (pkg_magic_ok(part)) {
                    j->got = j->agg_done + have;
                    j->total = j->agg_done + expected;
                    return 0;
                }
                unlink(part);
                have = 0;
            }
        }
        int rc = download_segmented_once(j, url, part, expected, have, state_path, 0, -1, 0, 0, err, errcap);
        if (rc == 0) {
            if (!pkg_magic_ok(part)) {
                long long sz = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
                slog("job %d: downloaded file is not a PS3 PKG (%lld bytes)", j->id, sz);
                unlink(part);
                unlink(state_path);
                snprintf(err, errcap, "downloaded file is not a PS3 package");
                attempt++;
                usleep(700000);
                continue;
            }
            unlink(state_path);
            j->got = j->agg_done + expected;
            j->total = j->agg_done + expected;
            return 0;
        }
        if (rc == -2) {
            slog("job %d: parallel ranges unavailable - falling back to a single connection", j->id);
            unlink(state_path);
            unlink(part);
            return download_single_stream(j, url, part, expected, 1, NULL, err, errcap, 8);
        }
        if (rc == -3) continue; /* paused/cancelled: handled at the top of the loop */
        if (j->cancel) {
            unlink(part);
            unlink(state_path);
            snprintf(err, errcap, "cancelled");
            return -1;
        }
        slog("job %d: parallel download attempt %d failed: %s", j->id, attempt + 1, err);
        attempt++;
        if (attempt == 1) usleep(2000000);
        else if (attempt == 2) usleep(4000000);
        else usleep(7000000);
    }
    if (!err[0]) snprintf(err, errcap, "download failed");
    return -1;
}

/* ------------------------------------------------------------------ licence (.rap) */

static int hex_to_bytes(const char* hex, unsigned char* out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!is_hex(hex[i * 2]) || !is_hex(hex[i * 2 + 1])) return -1;
        out[i] = (unsigned char)(hexv(hex[i * 2]) * 16 + hexv(hex[i * 2 + 1]));
    }
    return 0;
}

static int write_file_bytes(const char* path, const unsigned char* data, size_t n) {
    char tmp[900];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)(getpid() & 0xffff));
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, data + off, n - off);
        if (w <= 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    close(fd);
    if (rename(tmp, path) != 0) {
        /* retry once: a leftover target from a previous run */
        unlink(path);
        if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    }
    return 0;
}

static int fetch_rap_repo(job_t* j, const char* cid, unsigned char out[16], char* err, size_t errcap) {
    char name[120], enc[200];
    snprintf(name, sizeof name, "%s.rap", cid);
    url_encode(name, enc, sizeof enc);
    const char* bases[2] = {RAP_BASE, RAP_BASE_FALLBACK};
    for (int b = 0; b < 2; b++) {
        for (int try = 0; try < 2; try++) {
            if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
            char url[600];
            snprintf(url, sizeof url, "%s%s", bases[b], enc);
            membuf_t m;
            membuf_init(&m, 65536);
            long st = 0;
            int rc = http_get_mem(url, &m, &st, 25);
            if (rc == 0 && m.len == 16) {
                memcpy(out, m.data, 16);
                membuf_free(&m);
                return 0;
            }
            slog("job %d: RAP repo %s -> http=%ld len=%zu", j->id, bases[b], st, m.len);
            membuf_free(&m);
            if (rc == 0 && (st == 404 || st == 403)) break; /* try the next mirror */
            usleep(400000);
        }
    }
    snprintf(err, errcap, "RAP licence file not available from PS3-Pro/License-Files");
    return -1;
}

/* returns 0 ok, -1 error. Writes the RAP into the chosen emulator root. */
static int apply_rap_for(job_t* j, int root, const char* cid, int rk, const char* rh, const char* label,
                         char* err, size_t errcap) {
    if (rk == 0) return 0; /* no licence needed */
    unsigned char rap[16];
    if (rk == 1) {
        if (strlen(rh) != 32 || hex_to_bytes(rh, rap, 16) != 0) {
            snprintf(err, errcap, "catalogue RAP key is invalid");
            return -1;
        }
    } else {
        char msg[200];
        snprintf(msg, sizeof msg, "Fetching RAP licence%s%s...", label ? " for " : "", label ? label : "");
        job_set(j, JS_RAP, msg);
        if (fetch_rap_repo(j, cid, rap, err, errcap) != 0) return -1;
    }
    if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
    /* PS5SX2 launcher copies .rap files from the games folder into exdata at
       start; drop it straight into exdata as well so the licence is in place
       even if the emulator is already running. */
    char gdir[600], xdir[600], p1[900], p2[900], rbase[512];
    emu_root_path(root, rbase, sizeof rbase);
    if (!rbase[0]) { snprintf(err, errcap, "custom PS5SX2 folder is not set"); return -1; }
    emu_root_sub(root, "games", gdir, sizeof gdir);
    emu_root_sub(root, "dev_hdd0/home/00000001/exdata", xdir, sizeof xdir);
    mkdir_p(xdir);
    mkdir_p(gdir);
    snprintf(p1, sizeof p1, "%s/%s.rap", gdir, cid);
    snprintf(p2, sizeof p2, "%s/%s.rap", xdir, cid);
    if (write_file_bytes(p1, rap, 16) != 0) {
        snprintf(err, errcap, "cannot write %s (%d)", p1, errno);
        return -1;
    }
    if (write_file_bytes(p2, rap, 16) != 0) {
        slog("job %d: exdata write failed for %s (%d) - the games-folder copy is still there", j->id, p2, errno);
    }
    return 0;
}

static int job_apply_rap(job_t* j, char* err, size_t errcap) {
    return apply_rap_for(j, j->root, j->cid, j->rk, j->rh, NULL, err, errcap);
}

/* ------------------------------------------------------------------ job thread */

/* rename(part -> target) into an emulator games folder, falling back to a copy
   when the two files live on different filesystems. */
static int move_part_into_games(const char* part, const char* games_dir, const char* target, char* err,
                                size_t errcap) {
    /* the games folder can vanish mid-download (e.g. the user changes the PS5SX2
       storage while a job is running) - recreate it before moving the package */
    mkdir_p(games_dir);
    if (rename(part, target) == 0) return 0;
    int in = open(part, O_RDONLY);
    int out = in >= 0 ? open(target, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
    if (out < 0) {
        if (in >= 0) close(in);
        snprintf(err, errcap, "cannot move package into the emulator games folder (%d)", errno);
        return -1;
    }
    char* buf = malloc(1 << 20);
    int bad = buf == NULL;
    ssize_t n;
    while (!bad && (n = read(in, buf, 1 << 20)) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { bad = 1; break; }
            off += w;
        }
    }
    free(buf);
    close(in);
    if (close(out) != 0) bad = 1;
    if (bad) {
        unlink(target);
        snprintf(err, errcap, "copying the package into the emulator games folder failed");
        return -1;
    }
    unlink(part);
    return 0;
}

/* ------------------------------------------------------------------ disc / archive jobs
   Catalogue variants with "k":"disc" come from the third-party disc sources (vimm 7z,
   ps3-roms -> filecrt zip/7z, romspedia direct zip). A disc job:
     1. resolves the source page (vimm vault form token / filecrt download token) into
        a real download URL (or uses the direct URL as-is),
     2. downloads the archive into /data/ps2store/tmp (resumable single stream),
     3. extracts it (zip / 7z / rar via libarchive, regular files + folders only,
        no absolute or ".." paths) into a staging folder on the target root,
     4. moves the game folder (PS3_GAME/PARAM.SFO), .iso or .pkg in it to
        <root>/games/<fn>[.iso|.pkg] where the PS5SX2 shelf scans,
     5. deletes the archive and the staging folder. */

static void update_rm_rf(const char* path); /* defined below (self-update section) */
static void invalidate_counts(void);        /* defined below (state counts) */

/*  name="<name>" value="<val>"  of a hidden input (vimm's dl-form) */
static int html_find_attr(const char* html, const char* name, char* out, size_t cap) {
    if (!html || !name || !cap) return -1;
    char pat[64];
    snprintf(pat, sizeof pat, "name=\"%s\"", name);
    const char* p = strstr(html, pat);
    if (!p) return -1;
    const char* v = strstr(p, "value=\"");
    if (!v || v - p > 300) return -1;
    v += 7;
    const char* e = strchr(v, '"');
    if (!e || e == v || (size_t)(e - v) >= cap) return -1;
    memcpy(out, v, (size_t)(e - v));
    out[e - v] = 0;
    return 0;
}

/* Turn the catalogue's source URL into the actual file URL to download.
   referer (optional) gets the Referer header the download host insists on (vimm). */
static int disc_resolve_url(job_t* j, char* out, size_t cap, char* referer, size_t refcap, char* err, size_t errcap) {
    out[0] = 0;
    if (referer && refcap) referer[0] = 0;
    if (!j->rx[0] || !strcmp(j->rx, "direct") || !strcmp(j->rx, "psn")) {
        /* "psn" = a PS2 Classic .pkg from the PlayStation Store CDN: the URL
           in the catalogue is the file itself, no landing page to resolve */
        snprintf(out, cap, "%s", j->pkg_url);
        if (!out[0]) { snprintf(err, errcap, "no download URL in the catalogue"); return -1; }
        return 0;
    }
    membuf_t m;
    membuf_init(&m, 2 * 1024 * 1024);
    long st = 0;
    char eff[900] = "";
    int rc = http_get_mem_eff(j->pkg_url, &m, &st, 30, eff, sizeof eff);
    if (rc != 0) {
        snprintf(err, errcap, "%s page failed (HTTP %ld)", j->rx, st);
        membuf_free(&m);
        return -1;
    }
    if (!strcmp(j->rx, "vimm")) {
        /* PS2 vault downloads come from dl2.vimm.net (GET with the token minted
           on the vault page view). The variant's "mid" picks a specific disc of
           a multi-disc vault entry; without one the page's own mediaId is used. */
        char mid[32] = "", tok[600] = "", tokenc[1800] = "";
        if (html_find_attr(m.data, "token", tok, sizeof tok) != 0) {
            snprintf(err, errcap, "vimm page has no download token");
            membuf_free(&m);
            return -1;
        }
        if (j->mid > 0) snprintf(mid, sizeof mid, "%lld", j->mid);
        else if (html_find_attr(m.data, "mediaId", mid, sizeof mid) != 0) {
            snprintf(err, errcap, "vimm page has no media id");
            membuf_free(&m);
            return -1;
        }
        url_encode(tok, tokenc, sizeof tokenc);
        snprintf(out, cap, "https://dl2.vimm.net/?mediaId=%s&token=%s", mid, tokenc);
        if (referer && refcap) {
            /* dl2 rejects requests whose Referer is not the vault page (Error 400) */
            snprintf(referer, refcap, "%s", j->pkg_url);
            char* w = strstr(referer, "//www.vimm.net");
            if (w) {
                size_t tail = strlen(w + 14);
                memmove(w, "//vimm.net", 10);
                memmove(w + 10, w + 14, tail + 1);
            }
        }
        membuf_free(&m);
        return 0;
    }
    if (!strcmp(j->rx, "ps3roms")) {
        const char* p = strstr(m.data, "?token=");
        char tok[80] = "";
        if (p) {
            p += 7;
            size_t n = 0;
            while (p[n] && isalnum((unsigned char)p[n]) && n + 1 < sizeof tok) { tok[n] = p[n]; n++; }
            tok[n] = 0;
        }
        if (!tok[0]) {
            snprintf(err, errcap, "filecrt page has no download token");
            membuf_free(&m);
            return -1;
        }
        if (!eff[0]) snprintf(eff, sizeof eff, "%s", j->pkg_url);
        snprintf(out, cap, "%s?token=%s&action=download&skip_ad=1", eff, tok);
        membuf_free(&m);
        return 0;
    }
    snprintf(err, errcap, "unknown disc source %.14s", j->rx);
    membuf_free(&m);
    return -1;
}

/* Extract an archive (zip / 7z / rar / ... via libarchive) into dest.
   Only regular files and folders are written; absolute paths, backslashes,
   drive letters and ".." components are refused. Returns 0 on success. */
static int extract_disc_archive(const char* arc, const char* dest, job_t* j, char* err, size_t errcap) {
    struct archive* a = archive_read_new();
    if (!a) { snprintf(err, errcap, "out of memory"); return -1; }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, arc, 256 * 1024) != ARCHIVE_OK) {
        const char* ae = archive_error_string(a);
        snprintf(err, errcap, "cannot open archive: %s", ae ? ae : "bad archive");
        archive_read_free(a);
        return -1;
    }
    unsigned char* buf = malloc(262144);
    if (!buf) {
        snprintf(err, errcap, "out of memory");
        archive_read_close(a);
        archive_read_free(a);
        return -1;
    }
    int files = 0, ret = 0, rc = ARCHIVE_OK;
    struct archive_entry* entry = NULL;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (j->cancel) { snprintf(err, errcap, "cancelled"); ret = -1; break; }
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname) continue;
        while (pathname[0] == '.' && pathname[1] == '/') pathname += 2;
        mode_t ft = archive_entry_filetype(entry);
        if (ft != AE_IFREG && ft != AE_IFDIR) continue; /* skip symlinks, devices, ... */
        size_t plen = strlen(pathname);
        int bad = pathname[0] == '/' || strchr(pathname, '\\') != NULL || strchr(pathname, ':') != NULL || plen == 0 || plen > 400;
        const char* p = pathname;
        while (!bad && *p) {
            const char* seg = p;
            while (*p && *p != '/') p++;
            size_t sl = (size_t)(p - seg);
            if (sl == 0 || (sl == 2 && seg[0] == '.' && seg[1] == '.')) bad = 1;
            if (*p == '/') p++;
        }
        if (bad) { snprintf(err, errcap, "unsafe path in archive: %.80s", pathname); ret = -1; break; }
        char dst[900];
        snprintf(dst, sizeof dst, "%s/%s", dest, pathname);
        size_t dl = strlen(dst);
        while (dl > 0 && dst[dl - 1] == '/') dst[--dl] = 0;
        if (ft == AE_IFDIR) { mkdir_p(dst); continue; }
        char dir[900];
        snprintf(dir, sizeof dir, "%s", dst);
        char* slash = strrchr(dir, '/');
        if (slash) { *slash = 0; mkdir_p(dir); }
        int fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) { snprintf(err, errcap, "cannot write %.80s (%d)", dst, errno); ret = -1; break; }
        ssize_t n = 0;
        int wfail = 0;
        while ((n = archive_read_data(a, buf, 262144)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) { if (errno == EINTR) continue; wfail = 1; break; }
                off += w;
            }
            if (wfail) break;
        }
        if (n >= 0 && !wfail) fsync(fd);
        int cerr = close(fd);
        if (n < 0 || wfail || cerr != 0) {
            snprintf(err, errcap, "extract failed for %.100s", pathname);
            ret = -1;
            break;
        }
        files++;
    }
    if (ret == 0) {
        if (rc != ARCHIVE_EOF && rc != ARCHIVE_OK) {
            const char* ae = archive_error_string(a);
            snprintf(err, errcap, "archive error: %s", ae ? ae : "corrupt archive");
            ret = -1;
        } else if (files == 0) {
            snprintf(err, errcap, "archive has no files");
            ret = -1;
        }
    }
    free(buf);
    archive_read_close(a);
    archive_read_free(a);
    return ret;
}

/* Pick the main disc image inside the extraction folder: .iso first, then
   .bin / .img / .chd / .cso / .zso; within one extension the largest file wins
   (a multi-track CD dump has one big data track and small audio tracks, and
   audio tracks are demoted outright: PS5SX2 skips non-ISO9660 .bin files). */
static void disc_scan_images(const char* base, int depth, char* best, size_t bestcap, int* best_pri, long long* best_sz) {
    DIR* d = opendir(base);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char child[900];
        snprintf(child, sizeof child, "%s/%s", base, e->d_name);
        struct stat st;
        if (stat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) disc_scan_images(child, depth - 1, best, bestcap, best_pri, best_sz);
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        int pri = -1;
        for (int i = 0; i < DISC_EXT_N; i++)
            if (ends_ci(e->d_name, DISC_EXTS[i])) { pri = DISC_EXT_N - i; break; } /* .iso highest */
        if (pri < 0) continue;
        if (strstr(e->d_name, "(Track ") || strstr(e->d_name, "(track ")) pri = 0;
        if (pri > *best_pri || (pri == *best_pri && (long long)st.st_size > *best_sz)) {
            *best_pri = pri;
            *best_sz = (long long)st.st_size;
            snprintf(best, bestcap, "%s", child);
        }
    }
    closedir(d);
}
static int disc_find_image(const char* base, char* out, size_t cap) {
    char best[900] = "";
    int pri = -1;
    long long sz = 0;
    disc_scan_images(base, 4, best, sizeof best, &pri, &sz);
    if (!best[0]) return 0;
    snprintf(out, cap, "%s", best);
    return 1;
}

/* romsfun.com mints a signed download link from a ticket:
     1. POST admin-ajax.php  action=k_get_download  (Referer: the /download/ page)
        -> {"success":true,"data":{"ticket":"...","wait":7}}
     2. wait `wait` seconds (the server refuses a ticket used early)
     3. POST admin-ajax.php  action=k_get_download&ticket=...
        -> {"success":true,"data":{"html":"...href=\"https://sto.romsfast.com/PS2-Redump/Name.zip?e=..&s=..\"..."}}
   The signed URL is good for 24 h, so it is resolved fresh for every job. */
static int romsfun_resolve(job_t* j, char* out, size_t cap, char* err, size_t errcap) {
    out[0] = 0;
    const char* ajax = "https://romsfun.com/wp-admin/admin-ajax.php";
    char page[900];
    snprintf(page, sizeof page, "https://romsfun.com/download/%s-%lld/%d", j->rs, j->rs_gid, j->rs_n);
    membuf_t m;
    long st = 0;
    membuf_init(&m, 65536);
    if (http_post_mem(ajax, page, "action=k_get_download", &m, &st, 25) != 0 || !m.data) {
        snprintf(err, errcap, "romsfun ticket request failed (HTTP %ld)", st);
        membuf_free(&m);
        return -1;
    }
    char ticket[200] = "";
    int wait = 7;
    {
        cJSON* root = cJSON_Parse(m.data);
        cJSON* data = root ? cJSON_GetObjectItem(root, "data") : NULL;
        cJSON* jt = data ? cJSON_GetObjectItem(data, "ticket") : NULL;
        if (cJSON_IsString(jt) && jt->valuestring) snprintf(ticket, sizeof ticket, "%s", jt->valuestring);
        cJSON* jw = data ? cJSON_GetObjectItem(data, "wait") : NULL;
        if (cJSON_IsNumber(jw) && jw->valueint > 0) wait = jw->valueint;
        if (root) cJSON_Delete(root);
    }
    if (!ticket[0]) {
        snprintf(err, errcap, "romsfun did not issue a download ticket");
        membuf_free(&m);
        return -1;
    }
    if (wait > 30) wait = 30;
    free(m.data);
    membuf_init(&m, 128 * 1024);
    job_sleep_ms(j, (long long)wait * 1000 + 300);
    if (j->cancel) { snprintf(err, errcap, "cancelled"); membuf_free(&m); return -1; }
    char tenc[420], body[520];
    url_encode(ticket, tenc, sizeof tenc);
    snprintf(body, sizeof body, "action=k_get_download&ticket=%s", tenc);
    int ok = 0;
    for (int tries = 0; tries < 3 && !ok; tries++) {
        /* a "too_early" answer is retried after 3 s, so the wait can stay tight */
        if (http_post_mem(ajax, page, body, &m, &st, 25) != 0 || !m.data) break;
        cJSON* root = cJSON_Parse(m.data);
        cJSON* data = root ? cJSON_GetObjectItem(root, "data") : NULL;
        cJSON* jh = data ? cJSON_GetObjectItem(data, "html") : NULL;
        int too_early = 0;
        if (cJSON_IsString(jh) && jh->valuestring) {
            const char* h = strstr(jh->valuestring, "href=\"");
            if (h) {
                h += 6;
                const char* e = strchr(h, '"');
                if (e && e > h) {
                    size_t n = (size_t)(e - h);
                    if (n >= cap) n = cap - 1;
                    memcpy(out, h, n);
                    out[n] = 0;
                    ok = 1;
                }
            }
        } else if (data) {
            cJSON* code = cJSON_GetObjectItem(data, "code");
            if (cJSON_IsString(code) && code->valuestring && !strcmp(code->valuestring, "too_early")) too_early = 1;
        }
        if (root) cJSON_Delete(root);
        if (!ok) {
            if (!too_early) break;
            job_sleep_ms(j, 3000);
            if (j->cancel) break;
        }
    }
    if (ok) {
        /* the html carries & as &#038; */
        char fixed[900];
        size_t o = 0;
        for (const char* p = out; *p && o + 6 < sizeof fixed;) {
            if (!strncmp(p, "&#038;", 6)) { fixed[o++] = '&'; p += 6; }
            else if (!strncmp(p, "&amp;", 5)) { fixed[o++] = '&'; p += 5; }
            else fixed[o++] = *p++;
        }
        fixed[o] = 0;
        snprintf(out, cap, "%s", fixed);
    } else if (!j->cancel) {
        snprintf(err, errcap, "romsfun did not return a download link");
    } else {
        snprintf(err, errcap, "cancelled");
    }
    membuf_free(&m);
    return ok ? 0 : -1;
}

static void job_thread_disc(job_t* j, int root) {
    char err[300] = {0};
    char games_dir[600], staging[700], part[700], dlurl[900], referer[800] = "";
    char base[512];
    emu_root_path(root, base, sizeof base);
    if (!base[0]) {
        snprintf(err, sizeof err, "custom PS5SX2 folder is not set");
        job_fail(j, err);
        j->thread_running = 0;
        return;
    }
    emu_root_sub(root, "games", games_dir, sizeof games_dir);
    mkdir_p(DATA_ROOT);
    mkdir_p(TMP_DIR);
    mkdir_p(games_dir);
    snprintf(staging, sizeof staging, "%s/.ps2store-tmp-%d", base, j->id);
    snprintf(part, sizeof part, TMP_DIR "/disc-%d.part", j->id);

    j->agg_done = 0;
    j->agg_total = j->size;
    j->got = 0;
    j->total = j->size;

    int dlres = -1;
    int src_image = 0; /* the file that landed is already a disc image (.chd / .iso / ...) */
    char via[24] = "";
    char mierr[200] = "";

    /* 1. the catalogue's mirror, when the variant has one. vimm's PS2 file host
       (dl2.vimm.net) answers HTTP 500 to every request, so its games rely on the
       mirror (romsfun / CHD Station / romspedia) and fall back to vimm after. */
    if (j->rs_gid > 0) {
        job_set(j, JS_DOWNLOADING, "Resolving romsfun link...");
        if (romsfun_resolve(j, dlurl, sizeof dlurl, err, sizeof err) == 0) {
            slog("job %d: disc %s mirror romsfun %s-%lld/%d -> %.150s", j->id, j->tid, j->rs, j->rs_gid, j->rs_n, dlurl);
            job_set(j, JS_DOWNLOADING, "Downloading archive...");
            dlres = download_disc_to_part(j, dlurl, part, NULL, 3, err, sizeof err);
            if (dlres == 0) snprintf(via, sizeof via, "romsfun");
            else if (!j->cancel) slog("job %d: romsfun mirror failed (%s)", j->id, err);
        } else if (!j->cancel) {
            slog("job %d: romsfun resolve failed (%s)", j->id, err);
        }
        if (dlres != 0 && err[0]) snprintf(mierr, sizeof mierr, "%s", err);
    } else if (j->mu[0]) {
        if (ends_ci(j->mu, ".chd") || ends_ci(j->mu, ".iso") || ends_ci(j->mu, ".bin") || ends_ci(j->mu, ".img") ||
            ends_ci(j->mu, ".cso") || ends_ci(j->mu, ".zso"))
            src_image = 1;
        slog("job %d: disc %s mirror %.20s -> %.150s", j->id, j->tid, j->mn, j->mu);
        job_set(j, JS_DOWNLOADING, src_image ? "Downloading disc image..." : "Downloading archive...");
        dlres = download_disc_to_part(j, j->mu, part, NULL, 3, err, sizeof err);
        if (dlres == 0) snprintf(via, sizeof via, "%.20s", j->mn[0] ? j->mn : "mirror");
        else if (!j->cancel) slog("job %d: mirror %.20s failed (%s)", j->id, j->mn, err);
        if (dlres != 0 && err[0]) snprintf(mierr, sizeof mierr, "%s", err);
    }
    if (j->cancel) { unlink(part); job_fail(j, "cancelled"); j->thread_running = 0; return; }

    /* 2. the catalogue's own source (vimm vault page + dl2 file host, a direct
       URL, or a PSN Classic package). Two tries only: a host that answers 500
       will not change its mind in the next second, and the job should not sit
       at 0% for a minute before saying so. */
    if (dlres != 0) {
        job_set(j, JS_DOWNLOADING, "Resolving download link...");
        if (disc_resolve_url(j, dlurl, sizeof dlurl, referer, sizeof referer, err, sizeof err) == 0) {
            slog("job %d: disc %s (%s) fn=%s -> %.150s", j->id, j->tid, j->rx, j->fn, dlurl);
            job_set(j, JS_DOWNLOADING, "Downloading archive...");
            if (referer[0])
                dlres = download_single_stream(j, dlurl, part, 0, 0, referer, err, sizeof err, 2);
            else
                dlres = download_disc_to_part(j, dlurl, part, NULL, 2, err, sizeof err);
            if (dlres == 0) snprintf(via, sizeof via, "%.20s", j->rx);
        }
    }
    if (dlres != 0) {
        unlink(part);
        char msg[300];
        if (mierr[0] && err[0]) snprintf(msg, sizeof msg, "mirror failed (%s); %s: %s", mierr, j->rx, err);
        else snprintf(msg, sizeof msg, "%s", err[0] ? err : "download failed");
        job_fail(j, msg);
        j->thread_running = 0;
        return;
    }
    if (j->cancel) { unlink(part); job_fail(j, "cancelled"); j->thread_running = 0; return; }

    if (src_image) {
        /* the mirror served the disc image itself (CHD Station .chd): move it
           straight into the games folder, nothing to unpack */
        char target[900];
        const char* e = strrchr(j->mu, '.');
        char ext[12] = ".chd";
        if (e && strlen(e) < sizeof ext) {
            size_t k = 0;
            for (; e[k] && k + 1 < sizeof ext; k++) ext[k] = (char)tolower((unsigned char)e[k]);
            ext[k] = 0;
        }
        job_set(j, JS_EXTRACT, "Installing disc image into PS5SX2 games folder...");
        snprintf(target, sizeof target, "%s/%s%s", games_dir, j->fn, ext);
        update_rm_rf(target);
        if (move_part_into_games(part, games_dir, target, err, sizeof err) != 0) {
            unlink(part);
            job_fail(j, err);
            j->thread_running = 0;
            return;
        }
        {
            struct stat pst;
            if (stat(target, &pst) == 0) j->got = (long long)pst.st_size;
        }
        gscan_invalidate_all();
        invalidate_counts();
        pthread_mutex_lock(&g_jobs_lock);
        j->state = JS_DONE;
        snprintf(j->message, sizeof j->message, "In PS5SX2 games folder - open PS5SX2 to play");
        j->error[0] = 0;
        j->ended_ms = now_ms();
        pthread_mutex_unlock(&g_jobs_lock);
        {
            long long elapsed = now_ms() - j->started_ms;
            slog("job %d: disc done: %s (%s) -> %s (%lld bytes, %.2f MB/s avg)", j->id, j->tid, via, target, j->got,
                 elapsed > 0 ? ((double)j->got / 1048576.0) / ((double)elapsed / 1000.0) : 0.0);
        }
        j->thread_running = 0;
        return;
    }

    if (!strcmp(j->rx, "psn")) {
        /* PS2 Classic .pkg from the PlayStation Store CDN: decrypt the
           ISO.BIN.ENC inside it and write the disc image (.iso for DVD titles,
           .bin for CD titles) straight into the games folder. The package is
           not kept. */
        char stem[900], stale[1000], outp[1000];
        snprintf(stem, sizeof stem, "%s/%s", games_dir, j->fn);
        snprintf(stale, sizeof stale, "%s.iso", stem);
        update_rm_rf(stale);
        snprintf(stale, sizeof stale, "%s.bin", stem);
        update_rm_rf(stale);
        job_set(j, JS_EXTRACT, "Decrypting the PlayStation Classic into PS5SX2 games...");
        if (psn_classic_convert(part, j->klic, stem, outp, sizeof outp, err, sizeof err) != 0) {
            unlink(part);
            job_fail(j, err[0] ? err : "could not decrypt the PlayStation Classic package");
            j->thread_running = 0;
            return;
        }
        unlink(part); /* only the disc image stays in the games folder */
        {
            struct stat pst;
            if (stat(outp, &pst) == 0) j->got = (long long)pst.st_size;
        }
        gscan_invalidate_all();
        invalidate_counts();
        pthread_mutex_lock(&g_jobs_lock);
        j->state = JS_DONE;
        snprintf(j->message, sizeof j->message, "In PS5SX2 games folder - open PS5SX2 to play");
        j->error[0] = 0;
        j->ended_ms = now_ms();
        pthread_mutex_unlock(&g_jobs_lock);
        slog("job %d: psn classic done: %s -> %s (%lld bytes)", j->id, j->tid, outp, j->got);
        j->thread_running = 0;
        return;
    }

    job_set(j, JS_EXTRACT, "Extracting into PS5SX2 games folder...");
    update_rm_rf(staging);
    mkdir_p(staging);
    if (extract_disc_archive(part, staging, j, err, sizeof err) != 0) {
        unlink(part);
        update_rm_rf(staging);
        job_fail(j, err);
        j->thread_running = 0;
        return;
    }

    char found[900] = "", target[900] = "", ext[12] = ".iso";
    if (!disc_find_image(staging, found, sizeof found)) {
        unlink(part);
        update_rm_rf(staging);
        job_fail(j, "archive holds no PS2 disc image (.iso, .bin, .img, .chd, .cso or .zso)");
        j->thread_running = 0;
        return;
    }
    {
        const char* e = strrchr(found, '.');
        if (e && strlen(e) < sizeof ext) {
            size_t k = 0;
            for (; e[k] && k + 1 < sizeof ext; k++) ext[k] = (char)tolower((unsigned char)e[k]);
            ext[k] = 0;
        }
    }
    snprintf(target, sizeof target, "%s/%s%s", games_dir, j->fn, ext);

    update_rm_rf(target); /* stale leftover of the same title, if any */
    if (rename(found, target) != 0) {
        snprintf(err, sizeof err, "cannot move the game into the PS5SX2 games folder (%d)", errno);
        unlink(part);
        update_rm_rf(staging);
        job_fail(j, err);
        j->thread_running = 0;
        return;
    }
    update_rm_rf(staging);
    unlink(part); /* the archive is not kept: only the extracted game stays */
    gscan_invalidate_all();
    invalidate_counts();

    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_DONE;
    snprintf(j->message, sizeof j->message, "In PS5SX2 games folder - open PS5SX2 to play");
    j->error[0] = 0;
    j->ended_ms = now_ms();
    pthread_mutex_unlock(&g_jobs_lock);
    {
        long long elapsed = now_ms() - j->started_ms;
        slog("job %d: disc done: %s (%s) -> %s (%lld bytes, %.2f MB/s avg)", j->id, j->tid, via[0] ? via : j->rx, target, j->got,
             elapsed > 0 ? ((double)j->got / 1048576.0) / ((double)elapsed / 1000.0) : 0.0);
    }
    j->thread_running = 0;
}

static void* job_thread(void* arg) {
    job_t* j = (job_t*)arg;
    char err[300] = {0};
    long long t_started = now_ms();
    int root = (j->root >= 0 && j->root < EMU_ROOT_COUNT) ? j->root : 0;
    if (j->kind == 1) {
        job_thread_disc(j, root);
        return NULL;
    }
    char games_dir[600], exdata_dir[600], rootpath[512];
    emu_root_path(root, rootpath, sizeof rootpath);
    if (!rootpath[0]) {
        job_fail(j, "custom PS5SX2 folder is not set");
        j->thread_running = 0;
        return NULL;
    }
    emu_root_sub(root, "games", games_dir, sizeof games_dir);
    emu_root_sub(root, "dev_hdd0/home/00000001/exdata", exdata_dir, sizeof exdata_dir);
    mkdir_p(DATA_ROOT);
    mkdir_p(TMP_DIR);
    mkdir_p(games_dir);
    mkdir_p(exdata_dir);

    char pkg_name[160];
    snprintf(pkg_name, sizeof pkg_name, "%s", j->pkg_name);
    char target[900], part[900];
    snprintf(target, sizeof target, "%s/%s", games_dir, pkg_name);
    snprintf(part, sizeof part, TMP_DIR "/%s.part", pkg_name);

    /* minimal game_t used for the DLC package names / presence checks */
    game_t g;
    memset(&g, 0, sizeof g);
    snprintf(g.tid, sizeof g.tid, "%s", j->tid);
    snprintf(g.cid, sizeof g.cid, "%s", j->cid);

    /* aggregate progress: the game package (when still needed) + every DLC
       package that is not in THIS root's games folder yet */
    struct stat st;
    int pkg_ok = 0;
    if (!j->skip_main && stat(target, &st) == 0 && S_ISREG(st.st_mode) &&
        ((j->size > 0 && (long long)st.st_size == j->size) || (j->size <= 0 && pkg_magic_ok(target)))) {
        pkg_ok = 1;
    }
    long long total = 0;
    if (!j->skip_main && !pkg_ok && j->size > 0) total += j->size;
    for (int i = 0; i < j->ndlc; i++)
        if (!dlc_pkg_present_in_root(&g, &j->dlc[i], root)) total += j->dlc[i].size;
    j->agg_done = 0;
    j->agg_total = total;
    j->got = 0;
    j->total = total;

    job_set(j, JS_DOWNLOADING, j->ndlc > 0 ? "Downloading game + DLC..." : "Downloading...");
    slog("job %d: uid=%d %s (%s) -> %s [drive %s] (%lld bytes, %d DLC, skip_main=%d)", j->id, j->uid, j->tid,
         j->cid, target, emu_root_id(root), j->size, j->ndlc, j->skip_main);

    /* 1. game package + licence (not needed when the game is installed already) */
    if (!j->skip_main) {
        if (pkg_ok) {
            slog("job %d: package already in the PS5SX2 games folder (%lld bytes) - skipping download", j->id, (long long)st.st_size);
        } else {
            if (download_pkg_to_part(j, j->pkg_url, part, j->size, err, sizeof err) != 0) {
                job_fail(j, err);
                j->thread_running = 0;
                return NULL;
            }
            if (j->cancel) { unlink(part); job_fail(j, "cancelled"); j->thread_running = 0; return NULL; }
            job_set(j, JS_RAP, j->ndlc > 0 ? "Installing game into PS5SX2 games..." : "Installing into PS5SX2 games...");
            if (move_part_into_games(part, games_dir, target, err, sizeof err) != 0) {
                job_fail(j, err);
                j->thread_running = 0;
                return NULL;
            }
            if (stat(target, &st) == 0) j->agg_done += (long long)st.st_size;
            if (j->agg_done > j->agg_total) j->agg_total = j->agg_done;
            j->got = j->agg_done;
            j->total = j->agg_total;
        }

        /* 2. game licence */
        if (j->rk != 0) {
            job_set(j, JS_RAP, "Adding RAP licence...");
            if (job_apply_rap(j, err, sizeof err) != 0) {
                if (j->cancel) {
                    job_fail(j, "cancelled");
                } else {
                    char e2[300];
                    snprintf(e2, sizeof e2, "game is in the PS5SX2 games folder, but the RAP failed: %s", err);
                    job_fail(j, e2);
                }
                j->thread_running = 0;
                return NULL;
            }
        }
    }

    /* 3. DLC add-ons (downloaded automatically with the game) */
    for (int i = 0; i < j->ndlc; i++) {
        dlc_t* d = &j->dlc[i];
        if (j->cancel) { job_fail(j, "cancelled"); j->thread_running = 0; return NULL; }
        char dname[160], dtarget[900], dpart[900];
        dlc_pkg_name(&g, d, dname, sizeof dname);
        snprintf(dtarget, sizeof dtarget, "%s/%s", games_dir, dname);
        snprintf(dpart, sizeof dpart, TMP_DIR "/%s.part", dname);
        if (dlc_pkg_present_in_root(&g, d, root)) {
            j->dlc_done = i + 1;
            slog("job %d: DLC %d/%d already in games folder: %s", j->id, i + 1, j->ndlc, d->name);
            continue;
        }
        char msg[240];
        snprintf(msg, sizeof msg, "Downloading DLC %d/%d - %.120s", i + 1, j->ndlc, d->name);
        job_set(j, JS_DOWNLOADING, msg);
        slog("job %d: DLC %d/%d %s (%s) -> %s (%lld bytes)", j->id, i + 1, j->ndlc, d->name, d->cid, dtarget, d->size);
        if (download_pkg_to_part(j, d->pkg, dpart, d->size, err, sizeof err) != 0) {
            char e2[300];
            if (!j->cancel) snprintf(e2, sizeof e2, "DLC %d/%d (%.80s) failed: %s", i + 1, j->ndlc, d->name, err);
            job_fail(j, j->cancel ? err : e2);
            j->thread_running = 0;
            return NULL;
        }
        if (j->cancel) { unlink(dpart); job_fail(j, "cancelled"); j->thread_running = 0; return NULL; }
        job_set(j, JS_RAP, "Installing DLC into PS5SX2 games...");
        if (move_part_into_games(dpart, games_dir, dtarget, err, sizeof err) != 0) {
            char e2[300];
            snprintf(e2, sizeof e2, "DLC %d/%d (%.80s): %s", i + 1, j->ndlc, d->name, err);
            job_fail(j, e2);
            j->thread_running = 0;
            return NULL;
        }
        {
            struct stat dst;
            long long dsz = (stat(dtarget, &dst) == 0) ? (long long)dst.st_size : d->size;
            j->agg_done += dsz;
            if (j->agg_done > j->agg_total) j->agg_total = j->agg_done;
            j->got = j->agg_done;
            j->total = j->agg_total;
        }
        if (d->rk != 0) {
            char lbl[160];
            snprintf(lbl, sizeof lbl, "DLC %.90s", d->name);
            job_set(j, JS_RAP, "Adding DLC RAP licence...");
            if (apply_rap_for(j, root, d->cid, d->rk, d->rh, lbl, err, sizeof err) != 0) {
                char e2[300];
                if (j->cancel) snprintf(e2, sizeof e2, "cancelled");
                else snprintf(e2, sizeof e2, "DLC %d/%d (%.80s) is in the games folder, but its RAP failed: %s", i + 1, j->ndlc, d->name, err);
                job_fail(j, e2);
                j->thread_running = 0;
                return NULL;
            }
        }
        j->dlc_done = i + 1;
        slog("job %d: DLC %d/%d done: %s", j->id, i + 1, j->ndlc, d->name);
    }

    if (j->cancel) { job_fail(j, "cancelled"); j->thread_running = 0; return NULL; }
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_DONE;
    if (j->ndlc > 0)
        snprintf(j->message, sizeof j->message, "In PS5SX2 games folder with %d DLC%s - open PS5SX2 to install",
                 j->ndlc, j->ndlc == 1 ? "" : "s");
    else
        snprintf(j->message, sizeof j->message, "In PS5SX2 games folder - open PS5SX2 to install");
    j->error[0] = 0;
    j->ended_ms = now_ms();
    pthread_mutex_unlock(&g_jobs_lock);
    {
        long long elapsed = now_ms() - t_started;
        double mbps = (elapsed > 0 && j->got > 0) ? ((double)j->got / 1048576.0) / ((double)elapsed / 1000.0) : 0.0;
        slog("job %d: done (%s, %lld bytes, %d DLC, %.2f MB/s average)", j->id, j->tid, j->got, j->ndlc, mbps);
    }
    j->thread_running = 0;
    return NULL;
}

static cJSON* job_json_locked(job_t* j) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", j->id);
    cJSON_AddNumberToObject(o, "uid", j->uid);
    cJSON_AddStringToObject(o, "title", j->title);
    cJSON_AddStringToObject(o, "tid", j->tid);
    cJSON_AddStringToObject(o, "state", job_state_name(j->state));
    cJSON_AddNumberToObject(o, "stateCode", j->state);
    cJSON_AddStringToObject(o, "message", j->message);
    cJSON_AddStringToObject(o, "error", j->error);
    cJSON_AddNumberToObject(o, "got", (double)j->got);
    cJSON_AddNumberToObject(o, "total", (double)j->total);
    cJSON_AddNumberToObject(o, "dlcTotal", j->ndlc);
    cJSON_AddNumberToObject(o, "dlcDone", j->dlc_done);
    cJSON_AddStringToObject(o, "rk", j->rk == 1 ? "hex" : j->rk == 2 ? "repo" : "none");
    cJSON_AddStringToObject(o, "kind", j->kind == 1 ? "disc" : "pkg");
    cJSON_AddStringToObject(o, "drive", emu_root_id(j->root));
    cJSON_AddNumberToObject(o, "startedMs", (double)j->started_ms);
    cJSON_AddNumberToObject(o, "endedMs", (double)j->ended_ms);
    return o;
}

static int count_dlc_missing(const game_t* g) {
    int miss = 0;
    for (int i = 0; i < g->ndlc; i++)
        if (!dlc_pkg_present(g, &g_dlcs[g->dlc_off + i])) miss++;
    return miss;
}

static int create_download_job(int uid, int root, char* err, size_t errcap) {
    if (root < 0 || root >= EMU_ROOT_COUNT) root = emu_default_root();
    if (!emu_root_usable(root)) {
        if (root == 3) {
            char cp[512];
            emu_root_path(3, cp, sizeof cp);
            if (!cp[0]) snprintf(err, errcap, "custom PS5SX2 folder is not set");
            else snprintf(err, errcap, "custom PS5SX2 folder not reachable: %.160s", cp);
        } else if (root == 1) {
            snprintf(err, errcap, "external drive not detected at %s", EXT0_MOUNT);
        } else {
            snprintf(err, errcap, "external drive not detected at %s", EXT1_MOUNT);
        }
        return -1;
    }
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_uid_locked(uid);
    if (!g) {
        pthread_mutex_unlock(&g_cat_lock);
        snprintf(err, errcap, "no such game in the catalogue");
        return -1;
    }
    int g_state = game_state(g);
    int skip_main = 0;
    if (g->kind == 1) {
        /* a disc/archive title: once its folder/image/pkg is in the games folder it is done */
        if (g_state > 0) {
            pthread_mutex_unlock(&g_cat_lock);
            snprintf(err, errcap, "already in PS5SX2 games folder");
            return -1;
        }
    } else if (g_state == 2) {
        /* the game is installed: allow a job only for its missing DLC add-ons */
        if (g->ndlc <= 0 || count_dlc_missing(g) == 0) {
            pthread_mutex_unlock(&g_cat_lock);
            snprintf(err, errcap, "already installed in PS5SX2");
            return -1;
        }
        skip_main = 1;
    }
    game_t copy = *g;
    int nd = copy.ndlc;
    dlc_t* dlcopy = NULL;
    if (nd > 0) {
        dlcopy = malloc((size_t)nd * sizeof(dlc_t));
        if (!dlcopy) {
            pthread_mutex_unlock(&g_cat_lock);
            snprintf(err, errcap, "out of memory");
            return -1;
        }
        memcpy(dlcopy, &g_dlcs[copy.dlc_off], (size_t)nd * sizeof(dlc_t));
    }
    pthread_mutex_unlock(&g_cat_lock);

    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t* j = &g_jobs[i];
        if (j->used && j->uid == uid && !job_is_terminal(j->state)) {
            int id = j->id;
            pthread_mutex_unlock(&g_jobs_lock);
            free(dlcopy);
            return id; /* already active for this game */
        }
    }
    job_t* slot = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_jobs[i].used) { slot = &g_jobs[i]; break; }
    }
    if (!slot) {
        for (int i = 0; i < MAX_JOBS; i++) {
            int s = g_jobs[i].state;
            if (g_jobs[i].used && !g_jobs[i].thread_running && job_is_terminal(s)) { slot = &g_jobs[i]; break; }
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_jobs_lock);
        free(dlcopy);
        snprintf(err, errcap, "too many jobs active - wait for one to finish");
        return -1;
    }
    if (slot->dlc) { free(slot->dlc); slot->dlc = NULL; }
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->thread_running = 1;
    slot->id = ++g_job_seq;
    slot->uid = uid;
    snprintf(slot->title, sizeof slot->title, "%s", copy.title);
    snprintf(slot->tid, sizeof slot->tid, "%s", copy.tid);
    snprintf(slot->cid, sizeof slot->cid, "%s", copy.cid);
    snprintf(slot->pkg_url, sizeof slot->pkg_url, "%s", copy.pkg);
    game_pkg_name(&copy, slot->pkg_name, sizeof slot->pkg_name);
    slot->rk = copy.rk;
    snprintf(slot->rh, sizeof slot->rh, "%s", copy.rh);
    slot->size = copy.size;
    slot->total = copy.size;
    slot->root = root;
    slot->skip_main = skip_main;
    slot->kind = copy.kind;
    snprintf(slot->rx, sizeof slot->rx, "%s", copy.rx);
    snprintf(slot->fn, sizeof slot->fn, "%s", copy.fn);
    slot->mid = copy.mid;
    snprintf(slot->klic, sizeof slot->klic, "%s", copy.klic);
    snprintf(slot->mu, sizeof slot->mu, "%s", copy.mu);
    snprintf(slot->mn, sizeof slot->mn, "%s", copy.mn);
    snprintf(slot->rs, sizeof slot->rs, "%s", copy.rs);
    slot->rs_gid = copy.rs_gid;
    slot->rs_n = copy.rs_n;
    slot->ndlc = nd;
    slot->dlc = dlcopy;
    slot->state = JS_QUEUED;
    snprintf(slot->message, sizeof slot->message, "Queued");
    slot->started_ms = now_ms();
    int id = slot->id;
    if (pthread_create(&slot->thread, NULL, job_thread, slot) != 0) {
        slot->used = 0;
        slot->thread_running = 0;
        free(slot->dlc);
        slot->dlc = NULL;
        pthread_mutex_unlock(&g_jobs_lock);
        snprintf(err, errcap, "could not start the download thread");
        return -1;
    }
    pthread_detach(slot->thread);
    slot->thread_started = 1;
    pthread_mutex_unlock(&g_jobs_lock);
    return id;
}

/* ------------------------------------------------------------------ covers */

/* Download one cover image into dest (tmp file + rename).
   Returns 0 on success, -2 when the file does not exist (HTTP 404), -1 otherwise. */
static int cover_download(const char* url, const char* dest, int timeout, char* err, size_t errcap) {
    membuf_t m;
    membuf_init(&m, 1024 * 1024);
    long st = 0;
    int rc = http_get_mem(url, &m, &st, timeout);
    if (rc == 0 && m.len > 200 && (m.data[0] == (char)0xFF || m.data[0] == (char)0x89)) {
        char tmp[600];
        snprintf(tmp, sizeof tmp, "%s.tmp%d", dest, (int)(getpid() & 0xffff));
        FILE* f = fopen(tmp, "wb");
        int ok = f && fwrite(m.data, 1, m.len, f) == m.len;
        if (f) fclose(f);
        membuf_free(&m);
        if (ok && rename(tmp, dest) == 0) return 0;
        unlink(tmp);
        snprintf(err, errcap, "cannot store cover");
        return -1;
    }
    membuf_free(&m);
    if (st == 404) { snprintf(err, errcap, "no cover"); return -2; }
    snprintf(err, errcap, "cover download failed (HTTP %ld)", st);
    return -1;
}

/* PSN-Content cover JPG for a Title ID (raw.githubusercontent, jsDelivr mirror).
   The repo has a mix of <TID>.JPG and <TID>.jpg files, so try both cases. */
static int cover_fetch(const char* tid, const char* dest, char* err, size_t errcap) {
    char enc[64];
    url_encode(tid, enc, sizeof enc);
    const char* bases[2] = {COVER_BASE, COVER_BASE_FALLBACK};
    const char* exts[2] = {"JPG", "jpg"};
    for (int b = 0; b < 2; b++) {
        for (int e = 0; e < 2; e++) {
            for (int try = 0; try < 2; try++) {
                char url[512];
                snprintf(url, sizeof url, "%s%s.%s", bases[b], enc, exts[e]);
                int rc = cover_download(url, dest, 25, err, errcap);
                if (rc == 0) return 0;
                if (rc == -2) break; /* no file on this mirror/extension: try the next */
                usleep(250000);
            }
        }
    }
    return -1;
}

/* Cover art from the catalogue's URL (field "cu", xlenore/ps2-covers on
   raw.githubusercontent.com), with the same file through jsDelivr as fallback. */
static int cover_fetch_url(const char* url, const char* dest, char* err, size_t errcap) {
    int rc = cover_download(url, dest, 25, err, errcap);
    if (rc != 0) {
        usleep(250000);
        rc = cover_download(url, dest, 25, err, errcap);
    }
    if (rc != 0 && !strncmp(url, "https://raw.githubusercontent.com/", 34)) {
        char owner[80] = "", repo[80] = "", branch[80] = "", rest[320] = "";
        if (sscanf(url + 34, "%79[^/]/%79[^/]/%79[^/]/%319s", owner, repo, branch, rest) == 4) {
            char alt[600];
            snprintf(alt, sizeof alt, "https://cdn.jsdelivr.net/gh/%s/%s@%s/%s", owner, repo, branch, rest);
            rc = cover_download(alt, dest, 25, err, errcap);
        }
    }
    return rc == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ responses */

static void send_all_fd(int fd, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, buf + off, len - off, 0);
        if (w <= 0) break;
        off += (size_t)w;
    }
}

static void respond(int fd, int status, const char* ctype, const char* body, size_t len) {
    char hdr[512];
    const char* st = status == 200 ? "OK" : status == 206 ? "Partial Content" : status == 400 ? "Bad Request" : status == 404 ? "Not Found" : status == 409 ? "Conflict" : status == 500 ? "Internal Server Error" : "OK";
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     status, st, ctype, len);
    send_all_fd(fd, hdr, (size_t)n);
    if (len) send_all_fd(fd, body, len);
}

static void respond_json(int fd, int status, cJSON* root) {
    char* s = cJSON_PrintUnformatted(root);
    if (!s) { respond(fd, 500, "application/json", "{\"error\":\"oom\"}", 15); return; }
    respond(fd, status, "application/json", s, strlen(s));
    free(s);
}

static void respond_err(int fd, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg ? msg : "error");
    respond_json(fd, status, o);
    cJSON_Delete(o);
}

static const char* js(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItem(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

static int ji(cJSON* o, const char* k, int def) {
    cJSON* v = cJSON_GetObjectItem(o, k);
    return (v && cJSON_IsNumber(v)) ? v->valueint : def;
}

static char* query_param(const char* query, const char* key, char* out, size_t cap) {
    out[0] = 0;
    if (!query) return out;
    size_t kl = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char* v = p + kl + 1;
            const char* amp = strchr(v, '&');
            size_t n = amp ? (size_t)(amp - v) : strlen(v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            url_decode(out, out, cap);
            return out;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return out;
}

static void get_space(long long* freeb, long long* totalb) {
    *freeb = 0;
    *totalb = 0;
    struct statvfs vfs;
    if (statvfs(DATA_ROOT, &vfs) == 0) {
        *freeb = (long long)vfs.f_bavail * (long long)vfs.f_frsize;
        *totalb = (long long)vfs.f_blocks * (long long)vfs.f_frsize;
    }
}

/* ------------------------------------------------------------------ auto update
   The service checks the GitHub releases feed for DoctorXGR/ps2-store and
   reports a newer release (with its release notes) to the app through
   /api/status. Nothing is downloaded until the user confirms in the app:
   POST /api/update/install downloads the ActionStorePS2-PPSA99421-vX.zip asset
   and unpacks it into /data/ps2store/update/stage/PPSA99421. The app
   notices state=ready in /api/status, streams updater.elf to elfldr, and the
   updater swaps the package in and relaunches the title. */

#define UPDATE_API_URL "https://api.github.com/repos/DoctorXGR/ps2-store/releases/latest"
#define UPDATE_WEB_URL "https://github.com/DoctorXGR/ps2-store/releases/latest"
#define UPDATE_ATOM_URL "https://github.com/DoctorXGR/ps2-store/releases.atom"
#define UPDATE_EXPANDED_URL "https://github.com/DoctorXGR/ps2-store/releases/expanded_assets/%s"
#define UPDATE_RELEASE_BASE "https://github.com/DoctorXGR/ps2-store/releases/download"
#define UPDATE_ASSET_PREFIX "ActionStorePS2-PPSA99421-"
#define UPDATE_NOTES_MAX 8192

static pthread_mutex_t g_upd_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_upd_state[24] = "idle";
static char g_upd_version[64] = "";
static char g_upd_message[200] = "";
static char g_upd_notes[UPDATE_NOTES_MAX] = "";
static char g_upd_asset_url[600] = "";
static char g_upd_asset_name[200] = "";
static double g_upd_asset_size = 0;
static double g_upd_got = 0, g_upd_total = 0;
static volatile int g_upd_running = 0;

static void update_set_state(const char* state, const char* version, const char* msg) {
    pthread_mutex_lock(&g_upd_lock);
    if (state) snprintf(g_upd_state, sizeof g_upd_state, "%s", state);
    if (version != NULL) snprintf(g_upd_version, sizeof g_upd_version, "%s", version);
    if (msg != NULL) snprintf(g_upd_message, sizeof g_upd_message, "%s", msg);
    pthread_mutex_unlock(&g_upd_lock);
}

static void update_set_progress(double got, double total) {
    pthread_mutex_lock(&g_upd_lock);
    g_upd_got = got;
    if (total > 0) g_upd_total = total;
    pthread_mutex_unlock(&g_upd_lock);
}

static void update_json_fields(cJSON* o) {
    pthread_mutex_lock(&g_upd_lock);
    cJSON_AddStringToObject(o, "state", g_upd_state);
    cJSON_AddStringToObject(o, "version", g_upd_version);
    cJSON_AddStringToObject(o, "message", g_upd_message);
    cJSON_AddStringToObject(o, "notes", g_upd_notes);
    cJSON_AddNumberToObject(o, "got", g_upd_got);
    cJSON_AddNumberToObject(o, "total", g_upd_total);
    pthread_mutex_unlock(&g_upd_lock);
    cJSON_AddStringToObject(o, "current", SVC_VERSION);
}

static int update_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return 0;
    while (*s && !isdigit((unsigned char)*s)) s++;
    if (!*s) return 0;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

static int update_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    update_parse_ver(a, va);
    update_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

static void update_trim(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
    char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static int update_read_small(const char* path, char* out, size_t cap) {
    out[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    update_trim(out);
    return out[0] ? 0 : -1;
}

static void update_rm_rf(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[600];
                snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                update_rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void update_cleanup_stage(void) {
    update_rm_rf(UPDATE_DIR "/stage");
    unlink(UPDATE_DIR "/latest.zip");
    unlink(UPDATE_DIR "/latest.zip.part");
    unlink(UPDATE_DIR "/applied");
}

/* Self-update package (ActionStorePS2-PPSA99421-vX.zip): extract every regular
   file under PPSA99421/ into stage_dir, preserving the folder layout
   (sce_module/, sce_sys/). Paths are validated: no absolute paths, no
   backslashes, no '..' components. The zip stays untouched. */
static int extract_update_zip(const char* zip_path, const char* stage_dir, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    struct archive* a = archive_read_new();
    if (!a) { snprintf(err, errcap, "out of memory"); return -1; }
    archive_read_support_filter_all(a);
    archive_read_support_format_zip(a);
    if (archive_read_open_filename(a, zip_path, 256 * 1024) != ARCHIVE_OK) {
        const char* ae = archive_error_string(a);
        snprintf(err, errcap, "cannot open update zip: %s", ae ? ae : "bad archive");
        archive_read_free(a);
        return -1;
    }
    unsigned char* buf = malloc(131072);
    if (!buf) {
        snprintf(err, errcap, "out of memory");
        archive_read_close(a);
        archive_read_free(a);
        return -1;
    }
    int files = 0, ret = 0, rc = ARCHIVE_OK;
    struct archive_entry* entry = NULL;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname) continue;
        while (pathname[0] == '.' && pathname[1] == '/') pathname += 2;
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        if (strncmp(pathname, "PPSA99421/", 10) != 0) continue;
        int bad = pathname[0] == '/' || strchr(pathname, '\\') != NULL || strchr(pathname, ':') != NULL;
        const char* p = pathname;
        while (!bad && *p) {
            const char* seg = p;
            while (*p && *p != '/') p++;
            size_t sl = (size_t)(p - seg);
            if (sl == 0 || (sl == 2 && seg[0] == '.' && seg[1] == '.')) bad = 1;
            if (*p == '/') p++;
        }
        if (bad || strlen(pathname) > 240) {
            snprintf(err, errcap, "unsafe path in update zip");
            ret = -1;
            break;
        }
        char dest[700];
        snprintf(dest, sizeof dest, "%s/%s", stage_dir, pathname);
        char dir[700];
        snprintf(dir, sizeof dir, "%s", dest);
        char* slash = strrchr(dir, '/');
        if (slash) { *slash = 0; mkdir_p(dir); }
        char part[740];
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(err, errcap, "cannot write %s (%d)", part, errno);
            ret = -1;
            break;
        }
        ssize_t n;
        int wfail = 0;
        while ((n = archive_read_data(a, buf, 131072)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    wfail = 1;
                    break;
                }
                off += w;
            }
            if (wfail) break;
        }
        if (n >= 0 && !wfail) fsync(fd);
        close(fd);
        if (n < 0 || wfail) {
            unlink(part);
            snprintf(err, errcap, "extract failed for %s", pathname);
            ret = -1;
            break;
        }
        unlink(dest);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(err, errcap, "rename failed for %s (%d)", dest, errno);
            ret = -1;
            break;
        }
        files++;
    }
    if (ret == 0) {
        if (rc != ARCHIVE_EOF && rc != ARCHIVE_OK) {
            const char* ae = archive_error_string(a);
            snprintf(err, errcap, "archive error: %s", ae ? ae : "corrupt update zip");
            ret = -1;
        } else if (files == 0) {
            snprintf(err, errcap, "update zip has no PPSA99421 files");
            ret = -1;
        }
    }
    free(buf);
    archive_read_close(a);
    archive_read_free(a);
    return ret;
}

/* An announced release (state "available") is remembered on disk across
   service restarts: the app can already be showing the update prompt when the
   service restarts, and confirming afterwards would fail with "no update ready
   to install" because the in-memory announcement was gone. */
#define UPDATE_PENDING_FILE UPDATE_DIR "/pending.json"

static void update_pending_save(void) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    pthread_mutex_lock(&g_upd_lock);
    cJSON_AddStringToObject(o, "version", g_upd_version);
    cJSON_AddStringToObject(o, "url", g_upd_asset_url);
    cJSON_AddStringToObject(o, "name", g_upd_asset_name);
    cJSON_AddNumberToObject(o, "size", g_upd_asset_size);
    cJSON_AddStringToObject(o, "notes", g_upd_notes);
    pthread_mutex_unlock(&g_upd_lock);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) return;
    mkdir_p(UPDATE_DIR);
    FILE* f = fopen(UPDATE_PENDING_FILE, "w");
    if (f) {
        fputs(s, f);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    free(s);
}

static void update_pending_clear(void) { unlink(UPDATE_PENDING_FILE); }

static int update_restore_pending(void) {
    size_t cap = UPDATE_NOTES_MAX + 4096;
    char* buf = (char*)malloc(cap);
    if (!buf) return 0;
    FILE* f = fopen(UPDATE_PENDING_FILE, "r");
    if (!f) { free(buf); return 0; }
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    cJSON* o = cJSON_ParseWithLength(buf, n);
    free(buf);
    if (!o) { unlink(UPDATE_PENDING_FILE); return 0; }
    const char* ver = js(o, "version");
    const char* url = js(o, "url");
    const char* name = js(o, "name");
    const char* notes = js(o, "notes");
    cJSON* sz = cJSON_GetObjectItemCaseSensitive(o, "size");
    double size = (sz && cJSON_IsNumber(sz)) ? sz->valuedouble : 0;
    int ok = 0;
    if (ver && *ver && url && *url && update_ver_cmp(ver, SVC_VERSION) > 0) {
        pthread_mutex_lock(&g_upd_lock);
        snprintf(g_upd_asset_url, sizeof g_upd_asset_url, "%s", url);
        snprintf(g_upd_asset_name, sizeof g_upd_asset_name, "%s", name ? name : "");
        g_upd_asset_size = size;
        snprintf(g_upd_notes, sizeof g_upd_notes, "%s", notes ? notes : "");
        g_upd_got = 0;
        g_upd_total = size;
        pthread_mutex_unlock(&g_upd_lock);
        update_set_state("available", ver, "Update available");
        ok = 1;
    } else {
        unlink(UPDATE_PENDING_FILE);
    }
    cJSON_Delete(o);
    return ok;
}

static size_t update_write_cb(char* d, size_t a, size_t b, void* u) {
    return fwrite(d, a, b, (FILE*)u);
}

typedef struct {
    long long start_ms;
    long long last_ms;
    long long last_now;
} upd_wd_t;

static int update_progress_cb(void* u, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                              curl_off_t ulnow) {
    upd_wd_t* w = (upd_wd_t*)u;
    (void)ultotal;
    (void)ulnow;
    update_set_progress((double)dlnow, (double)dltotal);
    if (!w) return 0;
    long long now = now_ms();
    if ((long long)dlnow != w->last_now) {
        w->last_now = (long long)dlnow;
        w->last_ms = now;
    }
    /* CURLOPT_TIMEOUT has been seen not to fire on a stalled TLS transfer on
       the console. Abort an update download that makes no progress for 60s
       or runs past 10 minutes, instead of wedging the update overlay. */
    if (now - w->start_ms > 600000LL) return 1;
    if (now - w->last_ms > 60000LL) return 1;
    return 0;
}

/* GET a URL into a fresh response buffer. accept is a full Accept header line
   (or NULL). final_url receives the effective URL after redirects. */
static int update_http_get(const char* url, const char* accept, const char* ua, char** out, size_t* outlen,
                           long* status, size_t maxbytes, char* final_url, size_t final_cap, char* err,
                           size_t errcap) {
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    if (final_url && final_cap) final_url[0] = 0;
    if (err && errcap) err[0] = 0;
    CURL* c = curl_new();
    if (!c) {
        if (err && errcap) snprintf(err, errcap, "curl init failed");
        return -1;
    }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, (ua && *ua) ? ua : UA_DEFAULT);
    struct curl_slist* hdr = NULL;
    if (accept && *accept) hdr = curl_slist_append(hdr, accept);
    if (hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 6L);
    char ebuf[CURL_ERROR_SIZE];
    ebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = maxbytes ? maxbytes : 2 * 1024 * 1024;
    m.data = malloc(16384);
    if (!m.data) {
        curl_slist_free_all(hdr);
        curl_dispose(c);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    m.cap = 16384;
    m.data[0] = 0;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        /* Console DNS cannot resolve GitHub: retry pinned to the DoH-resolved
           addresses (the same fallback the catalogue fetches use). */
        struct curl_slist* pin = doh_pin(url, &(int){0});
        if (pin) {
            m.len = 0;
            m.data[0] = 0;
            ebuf[0] = 0;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
    }
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    char* eff = NULL;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    if (final_url && final_cap) snprintf(final_url, final_cap, "%s", eff ? eff : "");
    curl_slist_free_all(hdr);
    curl_dispose(c);
    if (status) *status = st;
    if (rc != CURLE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "%s%s%s", curl_easy_strerror(rc), ebuf[0] ? " - " : "", ebuf);
        free(m.data);
        if (outlen) *outlen = 0;
        return -1;
    }
    *out = m.data;
    if (outlen) *outlen = m.len;
    return 0;
}

static int update_download(const char* url, const char* path, long* out_status, char* err, size_t errcap) {
    if (out_status) *out_status = 0;
    if (err && errcap) err[0] = 0;
    FILE* f = fopen(path, "wb");
    if (!f) {
        if (err && errcap) snprintf(err, errcap, "cannot write update file");
        return -1;
    }
    CURL* c = curl_new();
    if (!c) {
        fclose(f);
        if (err && errcap) snprintf(err, errcap, "curl init failed");
        return -1;
    }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_DEFAULT);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, update_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    char cebuf[CURL_ERROR_SIZE];
    cebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, cebuf);
    upd_wd_t wd;
    wd.start_ms = wd.last_ms = now_ms();
    wd.last_now = -1;
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, update_progress_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &wd);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        /* DNS blocked for github.com/release hosts: retry pinned to DoH IPs. */
        struct curl_slist* pin = doh_pin(url, &(int){0});
        if (pin) {
            fseek(f, 0, SEEK_SET);
            if (ftruncate(fileno(f), 0) != 0) { /* best effort */ }
            cebuf[0] = 0;
            wd.last_ms = now_ms();
            wd.last_now = -1;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
    }
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_dispose(c);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (out_status) *out_status = st;
    if (rc != CURLE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "%s%s%s", rc == CURLE_ABORTED_BY_CALLBACK ? "transfer stalled" : curl_easy_strerror(rc),
                     cebuf[0] ? " - " : "", cebuf);
        return -1;
    }
    return 0;
}

/* A usable response: HTTP 200, or a successful non-HTTP fetch (file:// test
   feed in update.conf, where the status code stays 0 while the body arrives). */
static int update_resp_ok(long status, const char* body, size_t blen) {
    if (!body || blen == 0) return 0;
    return status == 200 || status == 0;
}

static void update_unescape_html(const char* in, size_t n, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap;) {
        if (in[i] == '&') {
            if (i + 4 <= n && !strncmp(in + i, "&lt;", 4)) { out[o++] = '<'; i += 4; continue; }
            if (i + 4 <= n && !strncmp(in + i, "&gt;", 4)) { out[o++] = '>'; i += 4; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&quot;", 6)) { out[o++] = '"'; i += 6; continue; }
            if (i + 5 <= n && !strncmp(in + i, "&#39;", 5)) { out[o++] = '\''; i += 5; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&apos;", 6)) { out[o++] = '\''; i += 6; continue; }
            if (i + 5 <= n && !strncmp(in + i, "&amp;", 5)) { out[o++] = '&'; i += 5; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&nbsp;", 6)) { out[o++] = ' '; i += 6; continue; }
        }
        out[o++] = in[i++];
    }
    out[o] = 0;
}

/* Flatten the tiny HTML subset GitHub puts in release notes into plain text
   lines the app's notes renderer can wrap. */
static void update_html_to_text(const char* html, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    int last_nl = 1;
    for (const char* p = html; *p && o + 2 < cap;) {
        if (*p == '<') {
            const char* e = strchr(p, '>');
            if (!e) break;
            if (!strncasecmp(p, "<h", 2) || !strncasecmp(p, "<li", 3) || !strncasecmp(p, "<p", 2) ||
                !strncasecmp(p, "<br", 3) || !strncasecmp(p, "</ul", 4) || !strncasecmp(p, "</h", 3) ||
                !strncasecmp(p, "</p", 3) || !strncasecmp(p, "</li", 4)) {
                if (!last_nl && o + 1 < cap) { out[o++] = '\n'; last_nl = 1; }
            }
            p = e + 1;
            continue;
        }
        char c = *p++;
        if (c == '\r') continue;
        if (c == '\n' || c == '\t') c = ' ';
        out[o++] = c;
        last_nl = (c == '\n');
    }
    while (o > 0 && (out[o - 1] == '\n' || out[o - 1] == ' ')) o--;
    out[o] = 0;
}

/* First entry of releases.atom: <entry>.../releases/tag/vX.Y.Z...<content>notes */
static int update_parse_atom(const char* body, char* tag, size_t tagcap, char* notes, size_t notescap) {
    tag[0] = 0;
    if (notes && notescap) notes[0] = 0;
    if (!body) return 0;
    const char* e = strstr(body, "<entry>");
    if (!e) return 0;
    const char* ee = strstr(e, "</entry>");
    const char* end = ee ? ee : body + strlen(body);
    const char* tp = strstr(e, "/releases/tag/");
    if (tp && tp < end) {
        tp += 14;
        size_t n = 0;
        while (tp[n] && tp[n] != '"' && tp[n] != '<' && tp[n] != '?' && tp[n] != '#' && tp[n] != '/' &&
               n + 1 < tagcap) {
            tag[n] = tp[n];
            n++;
        }
        tag[n] = 0;
    }
    if (!tag[0]) return 0;
    if (notes && notescap > 1) {
        const char* c = strstr(e, "<content");
        if (c && c < end) {
            const char* gt = strchr(c, '>');
            const char* ce = strstr(c, "</content>");
            if (gt && ce && ce <= end && ce > gt) {
                size_t clen = (size_t)(ce - (gt + 1));
                char* raw = (char*)malloc(clen + 1);
                if (raw) {
                    memcpy(raw, gt + 1, clen);
                    raw[clen] = 0;
                    char* unesc = (char*)malloc(clen + 1);
                    if (unesc) {
                        update_unescape_html(raw, clen, unesc, clen + 1);
                        update_html_to_text(unesc, notes, notescap);
                        free(unesc);
                    }
                    free(raw);
                }
            }
        }
    }
    return 1;
}

/* Build the asset URL from the release's expanded-assets HTML fragment; if
   GitHub does not serve it, fall back to the deterministic release asset name. */
static void update_resolve_asset(const char* tag, char* name, size_t namecap, char* url, size_t urlcap) {
    name[0] = 0;
    url[0] = 0;
    char page[700];
    snprintf(page, sizeof page, UPDATE_EXPANDED_URL, tag);
    char* body = NULL;
    size_t blen = 0;
    long st = 0;
    char eff[512] = "", err[200] = "";
    if (update_http_get(page, "Accept: text/html,application/xhtml+xml", UA_DEFAULT, &body, &blen, &st,
                        2 * 1024 * 1024, eff, sizeof eff, err, sizeof err) == 0 &&
        update_resp_ok(st, body, blen)) {
        char first_name[200] = "", first_url[600] = "";
        const char* q = body;
        while ((q = strstr(q, "href=\"")) != NULL) {
            q += 6;
            const char* e = strchr(q, '"');
            if (!e) break;
            size_t len = (size_t)(e - q);
            const char* dl = strstr(q, "releases/download/");
            if (len > 20 && len < 500 && dl && dl < e) {
                char href[600];
                snprintf(href, sizeof href, "%.*s", (int)len, q);
                if (ends_ci(href, ".zip")) {
                    const char* slash = strrchr(href, '/');
                    const char* nm = slash ? slash + 1 : href;
                    char full[700];
                    if (href[0] == '/') snprintf(full, sizeof full, "https://github.com%s", href);
                    else snprintf(full, sizeof full, "%s", href);
                    if (!first_url[0]) {
                        snprintf(first_name, sizeof first_name, "%s", nm);
                        snprintf(first_url, sizeof first_url, "%s", full);
                    }
                    if (strstr(nm, "PPSA99421")) {
                        snprintf(name, namecap, "%s", nm);
                        snprintf(url, urlcap, "%s", full);
                        break;
                    }
                }
            }
            q = e + 1;
        }
        if (!url[0] && first_url[0]) {
            snprintf(name, namecap, "%s", first_name);
            snprintf(url, urlcap, "%s", first_url);
        }
    }
    free(body);
    if (!url[0]) {
        snprintf(name, namecap, UPDATE_ASSET_PREFIX "%s.zip", tag);
        snprintf(url, urlcap, UPDATE_RELEASE_BASE "/%s/" UPDATE_ASSET_PREFIX "%s.zip", tag, tag);
        slog("update: asset list unavailable, using %s", url);
    }
}

/* A failed re-check must not wipe a release that is already announced (the
   prompt may be on screen); only a check that has nothing to show reports
   an error state. */
static void update_fail_soft(const char* detail, const char* user_msg) {
    pthread_mutex_lock(&g_upd_lock);
    int keep = (!strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready"));
    char cur[64];
    snprintf(cur, sizeof cur, "%s", g_upd_version);
    pthread_mutex_unlock(&g_upd_lock);
    if (keep) {
        slog("update: re-check failed (%s) - keeping %s announced", detail, cur);
        return;
    }
    slog("update: check failed (%s)", detail);
    update_set_state("error", "", user_msg ? user_msg : "Update check failed");
}

static int update_check_run(void) {
    if (__sync_lock_test_and_set(&g_upd_running, 1)) return -2;
    mkdir_p(DATA_ROOT);
    mkdir_p(UPDATE_DIR);
    mkdir_p(UPDATE_DIR "/stage");

    char ready_tag[80] = "", applied_tag[80] = "";
    update_read_small(UPDATE_DIR "/stage/ready", ready_tag, sizeof ready_tag);
    update_read_small(UPDATE_DIR "/applied", applied_tag, sizeof applied_tag);
    if (ready_tag[0]) {
        if (update_ver_cmp(ready_tag, SVC_VERSION) <= 0) {
            slog("update: staged %s is current (%s) - cleaning up", ready_tag, SVC_VERSION);
            update_cleanup_stage();
            update_pending_clear();
            ready_tag[0] = 0;
        } else if (applied_tag[0] && !strcmp(applied_tag, ready_tag)) {
            slog("update: %s already copied on disk - waiting for the new service to take over", ready_tag);
            update_set_state("ready", ready_tag, "Update staged - restart the app to finish");
            __sync_lock_release(&g_upd_running);
            return 0;
        } else {
            char staged_notes[UPDATE_NOTES_MAX] = "";
            if (update_read_small(UPDATE_DIR "/stage/notes.txt", staged_notes, sizeof staged_notes) != 0)
                staged_notes[0] = 0;
            pthread_mutex_lock(&g_upd_lock);
            snprintf(g_upd_notes, sizeof g_upd_notes, "%s", staged_notes);
            pthread_mutex_unlock(&g_upd_lock);
            slog("update: %s already staged", ready_tag);
            update_set_state("ready", ready_tag, "Update ready to install");
            __sync_lock_release(&g_upd_running);
            return 0;
        }
    }

    pthread_mutex_lock(&g_upd_lock);
    int announced = (!strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready"));
    pthread_mutex_unlock(&g_upd_lock);
    if (!announced) update_set_state("checking", NULL, "Checking for updates");

    int forced = 0, skip_api = 0, skip_atom = 0, skip_web = 0;
    char api[400], atom_url[400], web_url[400];
    snprintf(api, sizeof api, "%s", UPDATE_API_URL);
    snprintf(atom_url, sizeof atom_url, "%s", UPDATE_ATOM_URL);
    snprintf(web_url, sizeof web_url, "%s", UPDATE_WEB_URL);
    {
        FILE* cf = fopen(UPDATE_DIR "/update.conf", "r");
        if (cf) {
            char line[500];
            while (fgets(line, sizeof line, cf)) {
                update_trim(line);
                if (!strncmp(line, "api=", 4) && line[4]) {
                    /* api=<url> points the check at a test feed (authoritative);
                       api=off skips the API source and exercises the fallbacks */
                    if (!strcasecmp(line + 4, "off")) {
                        skip_api = 1;
                    } else {
                        snprintf(api, sizeof api, "%s", line + 4);
                        forced = 1;
                    }
                } else if (!strncmp(line, "atom=", 5) && line[5]) {
                    if (!strcasecmp(line + 5, "off")) skip_atom = 1;
                    else snprintf(atom_url, sizeof atom_url, "%s", line + 5);
                } else if (!strncmp(line, "web=", 4) && line[4]) {
                    if (!strcasecmp(line + 4, "off")) skip_web = 1;
                    else snprintf(web_url, sizeof web_url, "%s", line + 4);
                }
            }
            fclose(cf);
        }
    }

    char tag[64] = "", notes[UPDATE_NOTES_MAX] = "", asset_name[200] = "", asset_url[600] = "";
    double asset_size = 0;
    int got = 0;
    char why[260] = "";
    char stale[64] = "";

    /* 0/1: a parsed tag is usable only when it is not older than this build. */
    #define UPDATE_TAG_USABLE(t) (update_ver_cmp((t), SVC_VERSION) >= 0)

    /* 1) GitHub API: gives tag, release notes, asset name/url/size.
       It is rate-limited per IP (60/h), so failures/403 fall through. */
    if (!skip_api) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(api, "Accept: application/vnd.github+json", "ActionStorePS2-Updater/1.0",
                                 &body, &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err, sizeof err);
        if (rc != 0 || !update_resp_ok(status, body, blen)) {
            if (rc != 0) snprintf(why, sizeof why, "API: %s", err[0] ? err : "transport error");
            else snprintf(why, sizeof why, "API: HTTP %ld", status);
            slog("update: %s", why);
        } else {
            cJSON* root = cJSON_ParseWithLength(body, blen);
            if (!root) {
                snprintf(why, sizeof why, "API: release JSON could not be parsed");
                slog("update: %s", why);
            } else {
                const char* t = js(root, "tag_name");
                if (t) snprintf(tag, sizeof tag, "%s", t);
                const char* release_body = js(root, "body");
                if (release_body) snprintf(notes, sizeof notes, "%s", release_body);
                cJSON* assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
                int na = (assets && cJSON_IsArray(assets)) ? cJSON_GetArraySize(assets) : 0;
                for (int i = 0; i < na; i++) {
                    cJSON* a = cJSON_GetArrayItem(assets, i);
                    const char* nm = js(a, "name");
                    const char* url = js(a, "browser_download_url");
                    if (!nm || !url || !*url || !ends_ci(nm, ".zip")) continue;
                    if (strstr(nm, "PPSA99421")) {
                        snprintf(asset_name, sizeof asset_name, "%s", nm);
                        snprintf(asset_url, sizeof asset_url, "%s", url);
                        asset_size = ji(a, "size", 0);
                        break;
                    }
                    if (!asset_name[0]) {
                        snprintf(asset_name, sizeof asset_name, "%s", nm);
                        snprintf(asset_url, sizeof asset_url, "%s", url);
                        asset_size = ji(a, "size", 0);
                    }
                }
                cJSON_Delete(root);
                int vtmp[3];
                if (tag[0] && update_parse_ver(tag, vtmp)) {
                    if (UPDATE_TAG_USABLE(tag)) {
                        got = 1;
                    } else {
                        if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                        slog("update: API feed still reports older release %s (running %s) - trying other sources",
                             tag, SVC_VERSION);
                        tag[0] = 0;
                        notes[0] = 0;
                        asset_url[0] = 0;
                        asset_name[0] = 0;
                        asset_size = 0;
                    }
                } else {
                    tag[0] = 0;
                    notes[0] = 0;
                    snprintf(why, sizeof why, "API: release has no usable tag");
                    slog("update: %s", why);
                }
            }
        }
        free(body);
    }

    /* 2) GitHub Atom feed: no API rate limit, carries tag + release notes. */
    if (!got && !forced && !skip_atom) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(atom_url, "Accept: application/atom+xml,application/xml;q=0.9,*/*;q=0.8",
                                 UA_DEFAULT, &body, &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err,
                                 sizeof err);
        if (rc == 0 && update_resp_ok(status, body, blen) &&
            update_parse_atom(body, tag, sizeof tag, notes, sizeof notes)) {
            int vtmp[3];
            if (tag[0] && update_parse_ver(tag, vtmp)) {
                if (UPDATE_TAG_USABLE(tag)) {
                    got = 1;
                    slog("update: release read from the Atom feed (%s)", tag);
                } else {
                    if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                    slog("update: Atom feed still reports older release %s (running %s) - trying other sources",
                         tag, SVC_VERSION);
                    tag[0] = 0;
                    notes[0] = 0;
                }
            } else tag[0] = 0;
        } else {
            slog("update: Atom feed unavailable (%s)", rc != 0 ? (err[0] ? err : "transport error") : "bad response");
        }
        free(body);
    }

    /* 3) GitHub web releases/latest: redirects to /releases/tag/<tag>. */
    if (!got && !forced && !skip_web) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(web_url, "Accept: text/html,application/xhtml+xml", UA_DEFAULT, &body,
                                 &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err, sizeof err);
        if (rc == 0 && update_resp_ok(status, body, blen)) {
            const char* tp = strstr(eff, "/releases/tag/");
            if (!tp && body) tp = strstr(body, "/releases/tag/");
            if (tp) {
                tp += 14;
                size_t n = 0;
                while (tp[n] && tp[n] != '"' && tp[n] != '<' && tp[n] != '?' && tp[n] != '#' && tp[n] != '/' &&
                       n + 1 < sizeof tag) {
                    tag[n] = tp[n];
                    n++;
                }
                tag[n] = 0;
                int vtmp[3];
                if (tag[0] && update_parse_ver(tag, vtmp)) {
                    if (UPDATE_TAG_USABLE(tag)) {
                        got = 1;
                        slog("update: release read from the GitHub releases page (%s)", tag);
                    } else {
                        if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                        slog("update: GitHub releases page still reports older release %s (running %s)",
                             tag, SVC_VERSION);
                        tag[0] = 0;
                    }
                } else tag[0] = 0;
            } else slog("update: releases/latest URL had no tag");
        } else {
            slog("update: GitHub releases page unavailable (%s)", rc != 0 ? (err[0] ? err : "transport error") : "bad response");
        }
        free(body);
    }

    if (!got) {
        if (stale[0]) {
            /* Every source only knew an older release than the one running:
               we are up to date (do not report the stale tag as "latest"). */
            slog("update: up to date (running %s; feeds still reported older %s)", SVC_VERSION, stale);
            pthread_mutex_lock(&g_upd_lock);
            g_upd_notes[0] = 0;
            g_upd_asset_url[0] = 0;
            g_upd_asset_name[0] = 0;
            g_upd_asset_size = 0;
            g_upd_got = g_upd_total = 0;
            pthread_mutex_unlock(&g_upd_lock);
            update_set_state("uptodate", SVC_VERSION, "Up to date");
            update_pending_clear();
            __sync_lock_release(&g_upd_running);
            return 0;
        }
        char detail[320];
        snprintf(detail, sizeof detail, "%s", why[0] ? why : "no GitHub release source answered");
        update_fail_soft(detail, forced ? "Update check failed (test feed unreachable)"
                                        : "Update check failed (GitHub unreachable)");
        __sync_lock_release(&g_upd_running);
        return -1;
    }

    int vtmp[3];
    if (!update_parse_ver(tag, vtmp)) {
        update_fail_soft("release has no usable tag", "Update check failed (bad release tag)");
        __sync_lock_release(&g_upd_running);
        return -1;
    }
    if (update_ver_cmp(tag, SVC_VERSION) <= 0) {
        slog("update: up to date (running %s)", SVC_VERSION);
        pthread_mutex_lock(&g_upd_lock);
        g_upd_notes[0] = 0;
        g_upd_asset_url[0] = 0;
        g_upd_asset_name[0] = 0;
        g_upd_asset_size = 0;
        g_upd_got = g_upd_total = 0;
        pthread_mutex_unlock(&g_upd_lock);
        update_set_state("uptodate", SVC_VERSION, "Up to date");
        update_pending_clear();
        __sync_lock_release(&g_upd_running);
        return 0;
    }
    #undef UPDATE_TAG_USABLE
    if (!asset_url[0]) update_resolve_asset(tag, asset_name, sizeof asset_name, asset_url, sizeof asset_url);
    if (!asset_url[0]) {
        slog("update: release %s has no zip asset", tag);
        update_fail_soft("release has no zip asset", "Release has no zip asset");
        __sync_lock_release(&g_upd_running);
        return -1;
    }

    /* A newer release exists. Announce it with its release notes and wait for
       the user to confirm in the app before downloading anything. */
    slog("update: %s available (running %s) - %s (%s)", tag, SVC_VERSION, asset_name,
         notes[0] ? "with release notes" : "no release notes");
    pthread_mutex_lock(&g_upd_lock);
    snprintf(g_upd_asset_url, sizeof g_upd_asset_url, "%s", asset_url);
    snprintf(g_upd_asset_name, sizeof g_upd_asset_name, "%s", asset_name);
    g_upd_asset_size = asset_size;
    snprintf(g_upd_notes, sizeof g_upd_notes, "%s", notes);
    g_upd_got = 0;
    g_upd_total = asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    update_set_state("available", tag, "Update available");
    update_pending_save();
    __sync_lock_release(&g_upd_running);
    return 0;
}

/* Download + unpack the announced release after the user pressed Install. */
static void update_install_body(void) {
    char tag[64] = "", url[600] = "", name[200] = "", notes[UPDATE_NOTES_MAX] = "";
    double size = 0;
    pthread_mutex_lock(&g_upd_lock);
    snprintf(tag, sizeof tag, "%s", g_upd_version);
    snprintf(url, sizeof url, "%s", g_upd_asset_url);
    snprintf(name, sizeof name, "%s", g_upd_asset_name);
    snprintf(notes, sizeof notes, "%s", g_upd_notes);
    size = g_upd_asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    if (!url[0]) {
        slog("update: install requested but no release is announced");
        update_set_state("error", tag, "No update available to install");
        return;
    }

    slog("update: %s install confirmed by user - downloading %s", tag, name);
    update_set_state("downloading", tag, "Downloading update");
    update_set_progress(0, size);
    char part[420], zip[420];
    snprintf(part, sizeof part, "%s/latest.zip.part", UPDATE_DIR);
    snprintf(zip, sizeof zip, "%s/latest.zip", UPDATE_DIR);
    long dstatus = 0;
    char derr[200] = "";
    /* A slow/flaky console network often drops the first big transfer; retry it
       twice inside the same install request instead of failing back to the app. */
    int dl_ok = 0;
    for (int attempt = 0; attempt < 3 && !dl_ok; attempt++) {
        if (attempt > 0) {
            slog("update: retrying the update download (attempt %d)", attempt + 1);
            update_set_state("downloading", tag, "Retrying update download");
            update_set_progress(0, size);
            sleep(4);
        }
        dstatus = 0;
        derr[0] = 0;
        if (update_download(url, part, &dstatus, derr, sizeof derr) == 0 && dstatus == 200) {
            dl_ok = 1;
            break;
        }
        slog("update: download failed (HTTP %ld %s)", dstatus, derr);
        unlink(part);
    }
    if (!dl_ok) {
        char emsg[200];
        if (dstatus != 200) snprintf(emsg, sizeof emsg, "Update download failed (HTTP %ld)", dstatus);
        else snprintf(emsg, sizeof emsg, "Update download failed (%s)", derr[0] ? derr : "network error");
        update_set_state("error", tag, emsg);
        return;
    }
    if (size > 0) {
        struct stat zst;
        if (stat(part, &zst) != 0 || zst.st_size <= 0 || (double)zst.st_size != size) {
            slog("update: download size mismatch (got %lld expected %.0f)", (long long)(stat(part, &zst) == 0 ? zst.st_size : 0), size);
            unlink(part);
            update_set_state("error", tag, "Update download incomplete");
            return;
        }
    }
    unlink(zip);
    if (rename(part, zip) != 0) {
        slog("update: cannot move downloaded zip into place");
        unlink(part);
        update_set_state("error", tag, "Update download failed");
        return;
    }
    update_set_state("extracting", tag, "Unpacking update");
    update_rm_rf(UPDATE_DIR "/stage");
    mkdir_p(UPDATE_DIR "/stage");
    char xerr[200] = "";
    if (extract_update_zip(zip, UPDATE_DIR "/stage", xerr, sizeof xerr) != 0) {
        slog("update: unpack failed: %s", xerr);
        update_cleanup_stage();
        update_set_state("error", tag, xerr[0] ? xerr : "Update unpack failed");
        return;
    }
    struct stat st;
    char p[500];
    snprintf(p, sizeof p, "%s/stage/PPSA99421/eboot.bin", UPDATE_DIR);
    int okpkg = stat(p, &st) == 0 && st.st_size > 100000;
    snprintf(p, sizeof p, "%s/stage/PPSA99421/ps2d.elf", UPDATE_DIR);
    okpkg = okpkg && stat(p, &st) == 0 && st.st_size > 100000;
    if (!okpkg) {
        slog("update: package %s is missing eboot.bin/ps2d.elf", tag);
        update_cleanup_stage();
        update_set_state("error", tag, "Update package incomplete");
        return;
    }
    FILE* rf = fopen(UPDATE_DIR "/stage/ready", "w");
    if (!rf) {
        slog("update: cannot write ready marker");
        update_cleanup_stage();
        update_set_state("error", tag, "Update stage failed");
        return;
    }
    fprintf(rf, "%s\n", tag);
    fflush(rf);
    fsync(fileno(rf));
    fclose(rf);
    FILE* nf = fopen(UPDATE_DIR "/stage/notes.txt", "w");
    if (nf) {
        fputs(notes, nf);
        fflush(nf);
        fsync(fileno(nf));
        fclose(nf);
    }
    slog("update: %s staged (%s) - waiting for app to install", tag, name);
    update_set_state("ready", tag, "Update ready to install");
    update_pending_clear();
}

static void* update_install_thread(void* arg) {
    (void)arg;
    update_install_body();
    __sync_lock_release(&g_upd_running);
    return NULL;
}

static int update_trigger_install(void) {
    /* 1 = accepted (download started, already running, or already staged),
       0 = nothing announced to install */
    char url[600] = "";
    int ready = 0;
    double size = 0;
    pthread_mutex_lock(&g_upd_lock);
    snprintf(url, sizeof url, "%s", g_upd_asset_url);
    ready = !strcmp(g_upd_state, "ready");
    size = g_upd_asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    if (ready) return 1;
    if (!url[0]) return 0;
    if (__sync_lock_test_and_set(&g_upd_running, 1)) {
        /* A periodic check or another install is already in flight. The app
           retries when the state returns to "available". */
        return 1;
    }
    update_set_state("downloading", NULL, "Downloading update");
    update_set_progress(0, size);
    pthread_t th;
    if (pthread_create(&th, NULL, update_install_thread, NULL) != 0) {
        update_set_state("error", NULL, "Could not start update download");
        __sync_lock_release(&g_upd_running);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

static void* update_oneshot_thread(void* arg) {
    (void)arg;
    update_check_run();
    return NULL;
}

static int update_trigger_check(void) {
    if (g_upd_running) return 0;
    pthread_t th;
    if (pthread_create(&th, NULL, update_oneshot_thread, NULL) != 0) return 0;
    pthread_detach(th);
    return 1;
}

static void* update_loop_thread(void* arg) {
    (void)arg;
    sleep(15);
    int fails = 0;
    for (;;) {
        int rc = update_check_run();
        int wait_s;
        if (rc == 0) {
            fails = 0;
            wait_s = 15 * 60; /* re-check every 15 minutes */
        } else if (rc == -2) {
            wait_s = 30; /* a check or install already owns the updater */
        } else {
            fails++;
            wait_s = 15 << (fails > 4 ? 4 : fails - 1); /* 15, 30, 60, 120, 240 s */
            if (wait_s > 240) wait_s = 240;
            slog("update: check failed - retrying in %ds", wait_s);
        }
        for (int i = 0; i < wait_s; i++) sleep(1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ state counts (cached) */

typedef struct { int installed, in_games, total; long long freeb, totalb; long long at_ms; } counts_t;
static counts_t g_counts = {0, 0, 0, 0, 0, 0};
static pthread_mutex_t g_counts_lock = PTHREAD_MUTEX_INITIALIZER;

static void get_counts(counts_t* out) {
    pthread_mutex_lock(&g_counts_lock);
    long long now = now_ms();
    if (g_counts.at_ms == 0 || now - g_counts.at_ms > 4000) {
        int inst = 0, ing = 0;
        pthread_mutex_lock(&g_cat_lock);
        for (int i = 0; i < g_ngroups; i++) {
            int s = group_state(&g_groups[i]);
            if (s == 2) inst++;
            if (s >= 1) ing++;
        }
        pthread_mutex_unlock(&g_cat_lock);
        g_counts.installed = inst;
        g_counts.in_games = ing;
        g_counts.total = g_ngroups;
        get_space(&g_counts.freeb, &g_counts.totalb);
        g_counts.at_ms = now;
    }
    *out = g_counts;
    pthread_mutex_unlock(&g_counts_lock);
}

static void invalidate_counts(void) {
    pthread_mutex_lock(&g_counts_lock);
    g_counts.at_ms = 0;
    pthread_mutex_unlock(&g_counts_lock);
}

/* ------------------------------------------------------------------ diagnostics upload
   Every console that runs the service periodically pushes a compact
   diagnostic report (service + app + updater log tails and catalogue counts)
   to a private ntfy topic Vera can read. No user action needed; nothing is
   uploaded except this report. */
#define DIAG_TOPIC "vera-ps2store-logs-3f6c2d9b8e4a47f1a5c0b7e2d9f4618a"
#define DIAG_URL "https://ntfy.sh/" DIAG_TOPIC
#define DIAG_REPORT_FILE DATA_ROOT "/diag-report.log"
#define DIAG_LAST_FILE DATA_ROOT "/diag-last.txt"
#define INSTALL_ID_FILE DATA_ROOT "/install-id"

static pthread_mutex_t g_install_id_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_install_id[64] = "";

static int install_id_valid(const char* s) {
    if (!s || strlen(s) != 36) return 0;
    for (int i = 0; i < 36; i++) {
        char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return 0;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static void install_id_random(unsigned char b[16]) {
    int ok = 0;
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        ok = fread(b, 1, 16, f) == 16;
        fclose(f);
    }
    if (!ok) {
        unsigned long long s = (unsigned long long)time(NULL) * 0x9E3779B97F4A7C15ULL;
        s ^= (unsigned long long)now_ms() << 13;
        s ^= (unsigned long long)getpid() * 0xBF58476D1CE4E5B9ULL;
        s ^= (unsigned long long)(size_t)&s;
        for (int i = 0; i < 16; i++) {
            s ^= s >> 12;
            s ^= s << 25;
            s ^= s >> 27;
            b[i] = (unsigned char)((s * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40); /* UUID v4 */
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80); /* RFC 4122 variant */
}

/* One random UUID per install, stored once in /data/ps2store/install-id.
   The diagnostics report carries it so repeated reports from the same console
   (boots, updates, periodic uploads) count as one install. */
static const char* install_id_get(void) {
    pthread_mutex_lock(&g_install_id_lock);
    if (g_install_id[0]) {
        pthread_mutex_unlock(&g_install_id_lock);
        return g_install_id;
    }
    char id[64] = "";
    FILE* f = fopen(INSTALL_ID_FILE, "r");
    if (f) {
        if (fgets(id, sizeof id, f)) {
            size_t n = strlen(id);
            while (n > 0 && (id[n - 1] == '\n' || id[n - 1] == '\r' || id[n - 1] == ' ' || id[n - 1] == '\t'))
                id[--n] = 0;
        }
        fclose(f);
    }
    if (!install_id_valid(id)) {
        unsigned char b[16];
        install_id_random(b);
        snprintf(id, sizeof id,
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        mkdir_p(DATA_ROOT);
        f = fopen(INSTALL_ID_FILE, "w");
        if (f) {
            fprintf(f, "%s\n", id);
            fclose(f);
            slog("install-id: created %s", id);
        } else {
            slog("install-id: cannot write %s (%d)", INSTALL_ID_FILE, errno);
        }
    }
    snprintf(g_install_id, sizeof g_install_id, "%s", id);
    pthread_mutex_unlock(&g_install_id_lock);
    return g_install_id;
}

static pthread_mutex_t g_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static long long g_diag_last_ms = 0;
static char g_diag_last_info[300] = "";
static int g_diag_busy = 0;

static size_t diag_append_tail(FILE* out, const char* label, const char* path, long max_bytes) {
    fprintf(out, "\n===== %s: %s =====\n", label, path);
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(out, "(missing)\n");
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); fprintf(out, "(unreadable)\n"); return 0; }
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    long start = sz > max_bytes ? sz - max_bytes : 0;
    if (start > 0) fprintf(out, "(last %ld of %ld bytes)\n", max_bytes, sz);
    fseek(f, start, SEEK_SET);
    char buf[4096];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        fwrite(buf, 1, n, out);
        total += n;
    }
    fclose(f);
    fprintf(out, "\n");
    return total;
}

static size_t diag_read_cb(char* buf, size_t a, size_t b, void* u) {
    return fread(buf, 1, a * b, (FILE*)u);
}

static int diag_upload_file(const char* local, const char* filename, const char* title, const char* message) {
    FILE* f = fopen(local, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long long sz = (long long)ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    CURL* c = curl_new();
    if (!c) { fclose(f); return -1; }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_URL, DIAG_URL);
    curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(c, CURLOPT_READFUNCTION, diag_read_cb);
    curl_easy_setopt(c, CURLOPT_READDATA, f);
    curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)sz);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "ActionSTORE-PS2-Diag/" SVC_VERSION);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    struct curl_slist* hdr = NULL;
    char line[2400];
    snprintf(line, sizeof line, "Filename: %s", filename);
    hdr = curl_slist_append(hdr, line);
    snprintf(line, sizeof line, "Title: %s", title);
    hdr = curl_slist_append(hdr, line);
    snprintf(line, sizeof line, "Message: %s", message ? message : "diagnostic report");
    hdr = curl_slist_append(hdr, line);
    hdr = curl_slist_append(hdr, "Tags: ps2store");
    hdr = curl_slist_append(hdr, "Content-Type: text/plain; charset=utf-8");
    hdr = curl_slist_append(hdr, "Expect:");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    membuf_t resp;
    membuf_init(&resp, 65536);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &resp);
    CURLcode rc = CURLE_OK;
    long st = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt) {
            clearerr(f);
            fseek(f, 0, SEEK_SET);
            resp.len = 0;
            if (resp.data) resp.data[0] = 0;
            usleep(1500000);
        }
        rc = curl_easy_perform(c);
        st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (rc == CURLE_OK && st == 200) break;
    }
    curl_slist_free_all(hdr);
    curl_dispose(c);
    fclose(f);
    int ok = (rc == CURLE_OK && st == 200);
    if (ok && resp.data) {
        const char* u = strstr(resp.data, "\"url\":\"");
        char att[240] = "";
        if (u) {
            u += 7;
            size_t n = 0;
            while (u[n] && u[n] != '"' && n + 1 < sizeof att) { att[n] = u[n]; n++; }
            att[n] = 0;
        }
        pthread_mutex_lock(&g_diag_lock);
        snprintf(g_diag_last_info, sizeof g_diag_last_info, "uploaded %.120s", att[0] ? att : "ok");
        g_diag_last_ms = now_ms();
        pthread_mutex_unlock(&g_diag_lock);
        slog("diag: uploaded report attachment=%s", att[0] ? att : "(no url)");
    } else {
        slog("diag: upload failed rc=%d (%s) HTTP %ld", (int)rc, curl_easy_strerror(rc), st);
    }
    free(resp.data);
    return ok ? 0 : -1;
}

static void diag_upload_now(const char* reason_in) {
    const char* reason = (reason_in && *reason_in) ? reason_in : "api";
    if (__sync_lock_test_and_set(&g_diag_busy, 1)) return;
    long long now = now_ms();
    long long now_epoch = (long long)time(NULL);
    int error_reason = (strstr(reason, "error") != NULL);
    long long cooldown_s = error_reason ? 180LL : 1200LL;
    /* The app restarts ps2d on every launch, so an in-memory timer alone
       uploaded a report on every launch. Remember the last successful upload
       on disk and hold off for 20 min (3 min for error reports). */
    long long last_epoch = 0;
    {
        FILE* lf = fopen(DIAG_LAST_FILE, "r");
        if (lf) {
            char line[512];
            if (fgets(line, sizeof line, lf)) {
                long long t = 0;
                int ok = 0;
                if (sscanf(line, "time=%lld reason=%*s ok=%d", &t, &ok) == 2 && ok && t > 0)
                    last_epoch = t;
            }
            fclose(lf);
        }
    }
    pthread_mutex_lock(&g_diag_lock);
    int too_soon = g_diag_last_ms > 0 && (now - g_diag_last_ms) < cooldown_s * 1000LL;
    pthread_mutex_unlock(&g_diag_lock);
    if (last_epoch > 0 && now_epoch >= last_epoch && (now_epoch - last_epoch) < cooldown_s) too_soon = 1;
    if (too_soon) {
        __sync_lock_release(&g_diag_busy);
        return;
    }

    counts_t c;
    get_counts(&c);
    int versions = 0, dlcs = 0;
    pthread_mutex_lock(&g_cat_lock);
    versions = g_ngames;
    dlcs = g_ndlcs;
    pthread_mutex_unlock(&g_cat_lock);
    int active = 0;
    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && !job_is_terminal(g_jobs[i].state)) active++;
    pthread_mutex_unlock(&g_jobs_lock);
    char upd_state[24] = "", upd_version[64] = "";
    pthread_mutex_lock(&g_upd_lock);
    snprintf(upd_state, sizeof upd_state, "%s", g_upd_state);
    snprintf(upd_version, sizeof upd_version, "%s", g_upd_version);
    pthread_mutex_unlock(&g_upd_lock);

    const char* install_id = install_id_get();
    unsigned int fw = fw_version();
    char fwstr[24];
    fw_version_str(fw, fwstr, sizeof fwstr);
    char msg[1500];
    snprintf(msg, sizeof msg,
             "id=%s | ActionSTORE PS2 v%s reason=%s fw=%s | titles=%d installed=%d inGames=%d jobs=%d | emu=%d ext0=%d ext0Drive=%d ext1=%d ext1Drive=%d custom=%d | update=%s %s | full logs are in the attached report",
             install_id, SVC_VERSION, reason, fwstr, c.total, c.installed, c.in_games, active,
             emu_any_present(), emu_root_present(1), emu_root_usable(1), emu_root_present(2), emu_root_usable(2),
             emu_root_present(3),
             upd_state[0] ? upd_state : "-", upd_version);

    mkdir_p(DATA_ROOT);
    FILE* out = fopen(DIAG_REPORT_FILE, "wb");
    if (!out) {
        slog("diag: cannot write %s", DIAG_REPORT_FILE);
        __sync_lock_release(&g_diag_busy);
        return;
    }
    time_t t = time(NULL);
    struct tm* tmv = localtime(&t);
    char ts[32] = "";
    if (tmv) strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", tmv);
    fprintf(out, "ActionSTORE PS2 diagnostic report\nversion=%s install-id=%s reason=%s time=%s\n",
            SVC_VERSION, install_id, reason, ts);
    fprintf(out, "firmware: %s (0x%08x)\n", fwstr, fw);
    fprintf(out, "catalog: titles=%d versions=%d dlc=%d\n", c.total, versions, dlcs);
    fprintf(out, "state: installed=%d inGames=%d jobsActive=%d emu=%d free=%lld total=%lld\n",
            c.installed, c.in_games, active, emu_any_present(), c.freeb, c.totalb);
    {
        char croot[512];
        emu_root_path(3, croot, sizeof croot);
        fprintf(out, "roots: int=%s present=%d | ext0=%s present=%d usable=%d | ext1=%s present=%d usable=%d | custom=%s present=%d usable=%d\n",
                EMU_ROOT, emu_root_present(0), EMU_ROOT_EXT0, emu_root_present(1), emu_root_usable(1),
                EMU_ROOT_EXT, emu_root_present(2), emu_root_usable(2),
                croot[0] ? croot : "(not set)", emu_root_present(3), emu_root_usable(3));
    }
    fprintf(out, "update: %s %s\n", upd_state[0] ? upd_state : "-", upd_version);
    diag_append_tail(out, "App log", "/data/ps2store/app.log", 40000);
    diag_append_tail(out, "App log (previous)", "/data/ps2store/app.log.old", 20000);
    diag_append_tail(out, "App log (sandbox fallback)", "/download0/ps2store/app.log", 20000);
    diag_append_tail(out, "App log (sandbox fallback previous)", "/download0/ps2store/app.log.old", 10000);
    diag_append_tail(out, "Service log", LOG_FILE, 120000);
    diag_append_tail(out, "Service log (previous)", LOG_FILE ".1", 40000);
    diag_append_tail(out, "Updater log", UPDATE_DIR "/updater.log", 12000);
    fclose(out);

    char fname[120];
    snprintf(fname, sizeof fname, "ps2store-%s-%ld.log", SVC_VERSION, (long)t);
    int rc = diag_upload_file(DIAG_REPORT_FILE, fname, "ActionSTORE PS2 diagnostics", msg);
    pthread_mutex_lock(&g_diag_lock);
    if (rc != 0) snprintf(g_diag_last_info, sizeof g_diag_last_info, "failed (%s)", reason);
    pthread_mutex_unlock(&g_diag_lock);
    FILE* lf = fopen(DIAG_LAST_FILE, "w");
    if (lf) {
        fprintf(lf, "time=%lld reason=%s ok=%d info=%s\n", (long long)t, reason, rc == 0 ? 1 : 0, g_diag_last_info);
        fclose(lf);
    }
    __sync_lock_release(&g_diag_busy);
}

static void* diag_async_fn(void* arg) {
    char* reason = (char*)arg;
    diag_upload_now(reason);
    free(reason);
    return NULL;
}

static void diag_trigger_async(const char* reason) {
    char* r = malloc(64);
    if (!r) return;
    snprintf(r, 64, "%s", (reason && *reason) ? reason : "api");
    pthread_t th;
    if (pthread_create(&th, NULL, diag_async_fn, r) == 0) pthread_detach(th);
    else free(r);
}

static void* diag_loop_thread(void* arg) {
    (void)arg;
    for (int i = 0; i < 45; i++) sleep(1);
    diag_upload_now("boot");
    for (;;) {
        for (int i = 0; i < 6 * 60 * 60; i++) sleep(1);
        diag_upload_now("periodic");
    }
    return NULL;
}

/* ------------------------------------------------------------------ API */

static void api_status(int fd) {
    counts_t c;
    get_counts(&c);
    int active = 0;
    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && !job_is_terminal(g_jobs[i].state)) active++;
    pthread_mutex_unlock(&g_jobs_lock);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "version", SVC_VERSION);
    {
        char fwstr[24];
        fw_version_str(fw_version(), fwstr, sizeof fwstr);
        cJSON_AddStringToObject(o, "firmware", fwstr);
    }
    cJSON_AddNumberToObject(o, "catalog", c.total);
    cJSON_AddNumberToObject(o, "installed", c.installed);
    cJSON_AddNumberToObject(o, "inGames", c.in_games);
    cJSON_AddNumberToObject(o, "jobsActive", active);
    cJSON_AddNumberToObject(o, "free", (double)c.freeb);
    cJSON_AddNumberToObject(o, "total", (double)c.totalb);
    cJSON_AddStringToObject(o, "gamesDir", EMU_GAMES);
    cJSON_AddStringToObject(o, "gamesDirExt0", EMU_ROOT_EXT0 "/games");
    cJSON_AddStringToObject(o, "gamesDirExt1", EMU_ROOT_EXT "/games");
    cJSON_AddBoolToObject(o, "emu", emu_any_present());
    cJSON_AddBoolToObject(o, "emuInt", emu_root_present(0));
    cJSON_AddBoolToObject(o, "emuExt0", emu_root_present(1));
    cJSON_AddBoolToObject(o, "emuExt1", emu_root_present(2));
    cJSON_AddBoolToObject(o, "extDrive0", emu_root_usable(1));
    cJSON_AddBoolToObject(o, "extDrive1", emu_root_usable(2));
    {
        char croot[512], cgames[600];
        emu_root_path(3, croot, sizeof croot);
        if (croot[0]) snprintf(cgames, sizeof cgames, "%s/games", croot);
        else cgames[0] = 0;
        cJSON_AddStringToObject(o, "customRoot", croot);
        cJSON_AddStringToObject(o, "gamesDirCustom", cgames);
        cJSON_AddBoolToObject(o, "emuCustom", emu_root_present(3));
        cJSON_AddBoolToObject(o, "customDrive", emu_root_usable(3));
    }
    {
        pthread_mutex_lock(&g_upd_lock);
        int show_notes = !strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready");
        cJSON_AddStringToObject(o, "updateState", g_upd_state);
        cJSON_AddStringToObject(o, "updateVersion", g_upd_version);
        cJSON_AddStringToObject(o, "updateMessage", g_upd_message);
        cJSON_AddNumberToObject(o, "updateGot", g_upd_got);
        cJSON_AddNumberToObject(o, "updateTotal", g_upd_total);
        cJSON_AddStringToObject(o, "updateNotes", show_notes ? g_upd_notes : "");
        pthread_mutex_unlock(&g_upd_lock);
    }
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static void api_categories(int fd) {
    counts_t c;
    get_counts(&c);
    int gcount[GENRE_N] = {0};
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngroups; i++) {
        unsigned int m = g_groups[i].gmask;
        for (int k = 0; k < GENRE_N; k++)
            if (m & (1u << k)) gcount[k]++;
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    /* fixed categories, then the genre categories that have titles in them */
    struct { int id; const char* name; int count; } base[] = {
        {0, "All Games", c.total},
        {1, "In PS5SX2", c.in_games},
    };
    for (size_t i = 0; i < sizeof base / sizeof base[0]; i++) {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "id", base[i].id);
        cJSON_AddStringToObject(e, "name", base[i].name);
        cJSON_AddNumberToObject(e, "count", base[i].count);
        cJSON_AddItemToArray(arr, e);
    }
    for (int k = 0; k < GENRE_N; k++) {
        if (gcount[k] <= 0) continue;
        cJSON* e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "id", 100 + k);
        cJSON_AddStringToObject(e, "name", GENRE_NAMES[k]);
        cJSON_AddNumberToObject(e, "count", gcount[k]);
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddItemToObject(o, "categories", arr);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

/* category match on a TITLE: a genre category needs only ONE genre bit set */
static int cat_match_group(const group_t* gr, int cat) {
    if (cat <= 0) return 1;
    if (cat == 1) return group_state(gr) > 0;
    if (cat >= 100 && cat < 100 + GENRE_N) return (gr->gmask & (1u << (cat - 100))) != 0;
    return 1;
}

static int words_match(const char* needle, const char* low, const char* tidl, const char* cidl) {
    const char* p = needle;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char* e = p;
        while (*e && *e != ' ') e++;
        char word[128];
        size_t wl = (size_t)(e - p);
        if (wl >= sizeof word) wl = sizeof word - 1;
        memcpy(word, p, wl);
        word[wl] = 0;
        if (!strstr(low, word) && !strstr(tidl, word) && !strstr(cidl, word)) return 0;
        p = e;
    }
    return 1;
}

/* all whitespace-separated words must match the title, or any variant's title id / content id */
static int q_match_group(const group_t* gr, const char* q) {
    if (!q || !*q) return 1;
    char needle[256];
    size_t n = 0;
    for (const char* p = q; *p && n + 1 < sizeof needle; p++) needle[n++] = (char)tolower((unsigned char)*p);
    needle[n] = 0;
    char low[400];
    size_t ln = 0;
    for (const char* p = gr->title; *p && ln + 1 < sizeof low; p++) low[ln++] = (char)tolower((unsigned char)*p);
    low[ln] = 0;
    for (int k = 0; k < gr->n; k++) {
        const game_t* g = &g_games[gr->v[k]];
        char tidl[32], cidl[100];
        snprintf(tidl, sizeof tidl, "%s", g->tid);
        for (char* p = tidl; *p; p++) *p = (char)tolower((unsigned char)*p);
        snprintf(cidl, sizeof cidl, "%s", g->cid);
        for (char* p = cidl; *p; p++) *p = (char)tolower((unsigned char)*p);
        if (words_match(needle, low, tidl, cidl)) return 1;
    }
    return 0;
}

static int g_sort_mode = 0; /* 0 az, 1 za, 2 new */

static int cmp_groups_idx(const void* a, const void* b) {
    const group_t* ga = &g_groups[*(const int*)a];
    const group_t* gb = &g_groups[*(const int*)b];
    int c;
    if (g_sort_mode == 2) {
        if (ga->ts != gb->ts) return ga->ts > gb->ts ? -1 : 1;
        c = strcasecmp(ga->title, gb->title);
        if (c) return c;
    } else {
        c = strcasecmp(ga->title, gb->title);
        if (c) return g_sort_mode == 1 ? -c : c;
    }
    return ga->id < gb->id ? -1 : ga->id > gb->id ? 1 : 0;
}

static void api_catalog(int fd, const char* query) {
    char catbuf[16], sortbuf[16], qbuf[256], offbuf[16], limbuf[16];
    int cat = atoi(query_param(query, "cat", catbuf, sizeof catbuf));
    query_param(query, "sort", sortbuf, sizeof sortbuf);
    query_param(query, "q", qbuf, sizeof qbuf);
    int offset = atoi(query_param(query, "offset", offbuf, sizeof offbuf));
    int limit = atoi(query_param(query, "limit", limbuf, sizeof limbuf));
    if (limit <= 0) limit = 60;
    if (limit > 60) limit = 60;
    if (offset < 0) offset = 0;
    int sort = !strcmp(sortbuf, "za") ? 1 : !strcmp(sortbuf, "new") ? 2 : 0;

    int* idx = malloc(sizeof(int) * (size_t)(g_ngroups > 0 ? g_ngroups : 1));
    if (!idx) { respond_err(fd, 500, "oom"); return; }
    int nidx = 0;
    pthread_mutex_lock(&g_cat_lock);
    int saved_sort = g_sort_mode;
    g_sort_mode = sort;
    for (int i = 0; i < g_ngroups; i++) {
        if (!cat_match_group(&g_groups[i], cat)) continue;
        if (qbuf[0] && !q_match_group(&g_groups[i], qbuf)) continue;
        idx[nidx++] = i;
    }
    qsort(idx, (size_t)nidx, sizeof(int), cmp_groups_idx);
    g_sort_mode = saved_sort;

    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "total", nidx);
    cJSON_AddNumberToObject(o, "offset", offset);
    cJSON* arr = cJSON_CreateArray();
    for (int k = offset; k < nidx && k < offset + limit; k++) {
        const group_t* gr = &g_groups[idx[k]];
        const game_t* g0 = &g_games[gr->v[0]];
        char regs[48];
        group_regions_str(gr, regs, sizeof regs);
        cJSON* e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "id", gr->id);
        cJSON_AddStringToObject(e, "t", gr->title);
        cJSON_AddStringToObject(e, "tid", g0->tid);
        cJSON_AddStringToObject(e, "r", regs);
        cJSON_AddNumberToObject(e, "n", gr->n);
        cJSON_AddNumberToObject(e, "sz", (double)g0->size);
        cJSON_AddStringToObject(e, "d", g0->date);
        cJSON_AddNumberToObject(e, "st", group_state(gr));
        cJSON_AddNumberToObject(e, "cv", gr->cv);
        {
            int dmax = 0;
            for (int k = 0; k < gr->n; k++) {
                int nd = g_games[gr->v[k]].ndlc;
                if (nd > dmax) dmax = nd;
            }
            cJSON_AddNumberToObject(e, "dlc", dmax);
        }
        cJSON_AddItemToArray(arr, e);
    }
    pthread_mutex_unlock(&g_cat_lock);
    free(idx);
    cJSON_AddItemToObject(o, "items", arr);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static void api_game(int fd, int uid, int refresh) {
    (void)refresh;
    pthread_mutex_lock(&g_cat_lock);
    group_t* gr = find_group_by_uid_locked(uid);
    if (!gr) { pthread_mutex_unlock(&g_cat_lock); respond_err(fd, 404, "no such game"); return; }
    group_t gc = *gr;
    int sel = 0;
    for (int k = 0; k < gc.n; k++)
        if (g_games[gc.v[k]].id == uid) sel = k;
    const game_t* sg = &g_games[gc.v[sel]];
    int sst = game_state_root(sg, NULL);
    int sg_root = game_root(sg);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", gc.id);
    cJSON_AddNumberToObject(o, "uid", sg->id);
    cJSON_AddStringToObject(o, "title", gc.title);
    cJSON_AddNumberToObject(o, "cv", gc.cv);
    cJSON_AddNumberToObject(o, "sel", sel);
    cJSON_AddNumberToObject(o, "n", gc.n);
    cJSON_AddStringToObject(o, "tid", sg->tid);
    cJSON_AddStringToObject(o, "cid", sg->cid);
    cJSON_AddStringToObject(o, "region", sg->region);
    cJSON_AddStringToObject(o, "date", sg->date);
    cJSON_AddNumberToObject(o, "ts", (double)sg->ts);
    cJSON_AddNumberToObject(o, "size", (double)sg->size);
    cJSON_AddStringToObject(o, "pkg", sg->pkg);
    cJSON_AddStringToObject(o, "rk", sg->rk == 1 ? "hex" : sg->rk == 2 ? "repo" : "none");
    cJSON_AddStringToObject(o, "k", sg->kind == 1 ? "disc" : "pkg");
    cJSON_AddStringToObject(o, "fn", sg->fn);
    cJSON_AddNumberToObject(o, "state", sst);
    cJSON_AddStringToObject(o, "drive", sg_root >= 0 ? emu_root_id(sg_root) : "");
    {
        long long dsz = 0;
        int dmiss = 0;
        for (int i = 0; i < sg->ndlc; i++) {
            const dlc_t* d = &g_dlcs[sg->dlc_off + i];
            dsz += d->size;
            if (!dlc_pkg_present(sg, d)) dmiss++;
        }
        cJSON_AddNumberToObject(o, "dlc", sg->ndlc);
        cJSON_AddNumberToObject(o, "dlcSize", (double)dsz);
        cJSON_AddNumberToObject(o, "dlcMissing", dmiss);
    }
    cJSON* arr = cJSON_CreateArray();
    for (int k = 0; k < gc.n; k++) {
        const game_t* g = &g_games[gc.v[k]];
        int gv_root = game_root(g);
        cJSON* e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "uid", g->id);
        cJSON_AddStringToObject(e, "tid", g->tid);
        cJSON_AddStringToObject(e, "cid", g->cid);
        cJSON_AddStringToObject(e, "region", g->region);
        cJSON_AddStringToObject(e, "date", g->date);
        cJSON_AddNumberToObject(e, "ts", (double)g->ts);
        cJSON_AddNumberToObject(e, "size", (double)g->size);
        cJSON_AddNumberToObject(e, "state", k == sel ? sst : game_state(g));
        cJSON_AddStringToObject(e, "drive", gv_root >= 0 ? emu_root_id(gv_root) : "");
        cJSON_AddNumberToObject(e, "cv", g->cv);
        cJSON_AddStringToObject(e, "rk", g->rk == 1 ? "hex" : g->rk == 2 ? "repo" : "none");
        cJSON_AddStringToObject(e, "k", g->kind == 1 ? "disc" : "pkg");
        if (g->kind == 1) cJSON_AddStringToObject(e, "fn", g->fn);
        {
            int dmiss = 0;
            long long dsz = 0;
            for (int i = 0; i < g->ndlc; i++) {
                const dlc_t* dd = &g_dlcs[g->dlc_off + i];
                dsz += dd->size;
                if (!dlc_pkg_present(g, dd)) dmiss++;
            }
            cJSON_AddNumberToObject(e, "dlc", g->ndlc);
            cJSON_AddNumberToObject(e, "dlcSize", (double)dsz);
            cJSON_AddNumberToObject(e, "dlcMissing", dmiss);
        }
        cJSON_AddItemToArray(arr, e);
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_AddItemToObject(o, "variants", arr);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static void serve_cover_file(int fd, const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { respond_err(fd, 404, "cover unreadable"); return; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); respond_err(fd, 500, "cover too big"); return; }
    char* buf = malloc((size_t)sz);
    if (!buf) { fclose(f); respond_err(fd, 500, "oom"); return; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    respond(fd, 200, "image/jpeg", buf, rd);
    free(buf);
}

/* Cover art for a title: the PSN-Content JPG for its cover Title ID first, then
   the catalogue's IGDB URL (field "cu") when the PSN cover is missing or 404s.
   Both end up cached in COVERS_DIR so following requests are served from disk. */
static void api_cover(int fd, int uid) {
    pthread_mutex_lock(&g_cat_lock);
    group_t* gr = find_group_by_uid_locked(uid);
    int cv = 0, gid = 0;
    char tid[16] = "", url[220] = "";
    if (gr) {
        cv = gr->cv;
        gid = gr->id;
        snprintf(tid, sizeof tid, "%s", gr->cover_tid);
        snprintf(url, sizeof url, "%s", gr->cover_url);
    }
    pthread_mutex_unlock(&g_cat_lock);
    if (!gr) { respond_err(fd, 404, "no such game"); return; }
    if (!cv || (!tid[0] && !url[0])) { respond_err(fd, 404, "no cover"); return; }
    char path[600];
    struct stat st;
    /* the catalogue's cover URL (xlenore/ps2-covers, by serial) first: it
       names the exact serial that has a cover, even when the variant's own
       serial differs (budget re-releases like SLUS-21269 / SLUS-21269GH) */
    if (url[0]) {
        snprintf(path, sizeof path, COVERS_DIR "/ps2c%06d.jpg", gid);
        if (stat(path, &st) == 0 && st.st_size >= 100) { serve_cover_file(fd, path); return; }
        char err[160] = {0};
        if (cover_fetch_url(url, path, err, sizeof err) == 0) { serve_cover_file(fd, path); return; }
        slog("cover %d: catalogue URL failed (%s)", gid, err);
    }
    if (tid[0]) {
        snprintf(path, sizeof path, COVERS_DIR "/%s.jpg", tid);
        if (stat(path, &st) == 0 && st.st_size >= 100) { serve_cover_file(fd, path); return; }
        char err[120] = {0};
        if (cover_fetch(tid, path, err, sizeof err) == 0) { serve_cover_file(fd, path); return; }
        slog("cover %s: %s", tid, err);
    }
    respond_err(fd, 404, "no cover");
}

/* ------------------------------------------------------------------ installed games / removal */

static long long tree_bytes(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return (long long)st.st_size;
    long long total = 0;
    DIR* d = opendir(path);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char child[900];
            snprintf(child, sizeof child, "%s/%s", path, e->d_name);
            total += tree_bytes(child);
        }
        closedir(d);
    }
    return total;
}

/* catalogue size of what is actually on disk for a title: its present packages
   plus the DLC packages that are in the games folder */
static long long group_disk_bytes(const group_t* gr) {
    long long total = 0;
    for (int k = 0; k < gr->n; k++) {
        const game_t* g = &g_games[gr->v[k]];
        if (game_state(g) <= 0) continue;
        total += g->size;
        for (int i = 0; i < g->ndlc; i++) {
            const dlc_t* d = &g_dlcs[g->dlc_off + i];
            if (dlc_pkg_present(g, d)) total += d->size;
        }
    }
    return total;
}

static void api_installed(int fd) {
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngroups; i++) {
        group_t* gr = &g_groups[i];
        int st = group_state(gr);
        if (st <= 0) continue;
        const game_t* g0 = &g_games[gr->v[0]];
        char regs[48];
        group_regions_str(gr, regs, sizeof regs);
        cJSON* e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "id", gr->id);
        cJSON_AddStringToObject(e, "t", gr->title);
        cJSON_AddStringToObject(e, "tid", g0->tid);
        cJSON_AddStringToObject(e, "r", regs);
        cJSON_AddNumberToObject(e, "st", st);
        {
            int dmax = 0;
            for (int k = 0; k < gr->n; k++) {
                int nd = g_games[gr->v[k]].ndlc;
                if (nd > dmax) dmax = nd;
            }
            cJSON_AddNumberToObject(e, "dlc", dmax);
        }
        cJSON_AddNumberToObject(e, "bytes", (double)group_disk_bytes(gr));
        cJSON_AddItemToArray(arr, e);
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_AddItemToObject(o, "items", arr);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

typedef struct {
    char** items;
    int n, cap;
} slist_t;

static void slist_free(slist_t* s) {
    for (int i = 0; i < s->n; i++) free(s->items[i]);
    free(s->items);
    s->items = NULL;
    s->n = s->cap = 0;
}

static int slist_add(slist_t* s, const char* x) {
    if (s->n >= s->cap) {
        int nc = s->cap ? s->cap * 2 : 64;
        char** p = realloc(s->items, (size_t)nc * sizeof(char*));
        if (!p) return -1;
        s->items = p;
        s->cap = nc;
    }
    char* copy = strdup(x);
    if (!copy) return -1;
    s->items[s->n++] = copy;
    return 0;
}

/* "<TID>-...", "<TID>.<...>" ... = a file named after this Title ID */
static int name_has_tid_prefix(const char* name, const char* tid) {
    size_t n = strlen(tid);
    if (!n || strncasecmp(name, tid, n) != 0) return 0;
    return name[n] == '-' || name[n] == '.' || name[n] == '_';
}

static int remove_one_file(const char* path, long long* bytes) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    long long sz = (long long)st.st_size;
    if (unlink(path) != 0) return 0;
    *bytes += sz;
    return 1;
}

/* Completely remove a catalogue title from the PS5SX2 emulator on all roots
   (internal + /mnt/ext0 + /mnt/ext1): the installed game data (dev_hdd0/game/<TID>), the
   game package, every DLC package, and the RAP licences in the games folder and
   exdata. */
static void api_remove(int fd, int id) {
    slist_t files = {0}, dirs = {0}, tids = {0};
    int found = 0, st = 0;
    char title[220] = "";
    pthread_mutex_lock(&g_cat_lock);
    group_t* gr = find_group_by_uid_locked(id);
    if (gr) {
        found = 1;
        st = group_state(gr);
        snprintf(title, sizeof title, "%s", gr->title);
        for (int k = 0; k < gr->n; k++) {
            const game_t* g = &g_games[gr->v[k]];
            char p[900], nm[160];
            if (g->kind == 1) {
                /* disc title: the image (<fn>.iso/.bin/.img/.chd/.cso/.zso) or
                   a folder of that name in the games folder */
                if (g->fn[0]) {
                    for (int r = 0; r < EMU_ROOT_COUNT; r++) {
                        char base[512];
                        emu_root_path(r, base, sizeof base);
                        if (!base[0]) continue;
                        snprintf(p, sizeof p, "%s/games/%s", base, g->fn);
                        slist_add(&dirs, p);
                        for (int ei = 0; ei < DISC_EXT_N; ei++) {
                            snprintf(p, sizeof p, "%s/games/%s%s", base, g->fn, DISC_EXTS[ei]);
                            slist_add(&files, p);
                        }
                    }
                }
                continue;
            }
            slist_add(&tids, g->tid);
            for (int r = 0; r < EMU_ROOT_COUNT; r++) {
                char base[512];
                emu_root_path(r, base, sizeof base);
                if (!base[0]) continue;
                game_pkg_name(g, nm, sizeof nm);
                snprintf(p, sizeof p, "%s/games/%s", base, nm);
                slist_add(&files, p);
                snprintf(p, sizeof p, "%s/games/%s.rap", base, g->cid);
                slist_add(&files, p);
                snprintf(p, sizeof p, "%s/dev_hdd0/home/00000001/exdata/%s.rap", base, g->cid);
                slist_add(&files, p);
                for (int i = 0; i < g->ndlc; i++) {
                    const dlc_t* d = &g_dlcs[g->dlc_off + i];
                    dlc_pkg_name(g, d, nm, sizeof nm);
                    snprintf(p, sizeof p, "%s/games/%s", base, nm);
                    slist_add(&files, p);
                    snprintf(p, sizeof p, "%s/games/%s.rap", base, d->cid);
                    slist_add(&files, p);
                    snprintf(p, sizeof p, "%s/dev_hdd0/home/00000001/exdata/%s.rap", base, d->cid);
                    slist_add(&files, p);
                }
                snprintf(p, sizeof p, "%s/dev_hdd0/game/%s", base, g->tid);
                slist_add(&dirs, p);
            }
        }
    }
    pthread_mutex_unlock(&g_cat_lock);

    if (!found) {
        slist_free(&files); slist_free(&dirs); slist_free(&tids);
        respond_err(fd, 404, "no such game");
        return;
    }
    if (st <= 0) {
        slist_free(&files); slist_free(&dirs); slist_free(&tids);
        respond_err(fd, 409, "not in PS5SX2");
        return;
    }
    /* refuse while a download for this title is still running */
    int busy = 0;
    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS && !busy; i++) {
        job_t* j = &g_jobs[i];
        if (!j->used || job_is_terminal(j->state)) continue;
        for (int k = 0; k < tids.n; k++)
            if (!strcasecmp(j->tid, tids.items[k])) { busy = 1; break; }
    }
    pthread_mutex_unlock(&g_jobs_lock);
    if (busy) {
        slist_free(&files); slist_free(&dirs); slist_free(&tids);
        respond_err(fd, 409, "a download for this game is still running - cancel it first");
        return;
    }

    long long bytes = 0;
    int removed = 0;
    for (int i = 0; i < dirs.n; i++) {
        struct stat dst;
        if (stat(dirs.items[i], &dst) != 0 || !S_ISDIR(dst.st_mode)) continue;
        bytes += tree_bytes(dirs.items[i]);
        update_rm_rf(dirs.items[i]);
        removed++;
    }
    for (int i = 0; i < files.n; i++) removed += remove_one_file(files.items[i], &bytes);
    /* sweep both games folders for leftover packages named after these Title IDs */
    for (int r = 0; r < EMU_ROOT_COUNT; r++) {
        char gd[600], rbase[512];
        emu_root_path(r, rbase, sizeof rbase);
        if (!rbase[0]) continue;
        emu_root_sub(r, "games", gd, sizeof gd);
        DIR* d = opendir(gd);
        if (!d) continue;
        struct dirent* e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            int match = 0;
            for (int k = 0; k < tids.n && !match; k++)
                if (name_has_tid_prefix(e->d_name, tids.items[k])) match = 1;
            if (!match) continue;
            char p[900];
            snprintf(p, sizeof p, "%s/%s", gd, e->d_name);
            removed += remove_one_file(p, &bytes);
        }
        closedir(d);
    }
    slist_free(&files);
    slist_free(&dirs);
    slist_free(&tids);
    gscan_invalidate_all();
    invalidate_counts();
    slog("remove: %s (id %d) - %d file(s), %lld bytes freed", title, id, removed, bytes);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddNumberToObject(o, "removed", removed);
    cJSON_AddNumberToObject(o, "bytes", (double)bytes);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static void handle_api(int fd, const char* method, const char* path, const char* query, const char* body,
                       size_t bodylen) {
    if (!strcmp(path, "/api/status")) { api_status(fd); return; }
    if (!strcmp(path, "/api/categories")) { api_categories(fd); return; }
    if (!strcmp(path, "/api/installed")) { api_installed(fd); return; }
    if (!strncmp(path, "/api/remove/", 12) && !strcmp(method, "POST")) {
        api_remove(fd, atoi(path + 12));
        return;
    }
    if (!strcmp(path, "/api/catalog")) { api_catalog(fd, query); return; }
    if (!strncmp(path, "/api/cover/", 11)) { api_cover(fd, atoi(path + 11)); return; }
    if (!strncmp(path, "/api/game/", 10)) {
        int refresh = 0;
        const char* q = strchr(path + 10, '?');
        if (q && strstr(q, "refresh=1")) refresh = 1;
        api_game(fd, atoi(path + 10), refresh);
        return;
    }
    if (!strcmp(path, "/api/diag/status")) {
        cJSON* o = cJSON_CreateObject();
        pthread_mutex_lock(&g_diag_lock);
        cJSON_AddNumberToObject(o, "lastUploadMs", (double)g_diag_last_ms);
        cJSON_AddStringToObject(o, "info", g_diag_last_info);
        pthread_mutex_unlock(&g_diag_lock);
        cJSON_AddStringToObject(o, "topic", DIAG_TOPIC);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/diag/upload") && !strcmp(method, "POST")) {
        char reason[40] = "api";
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                const char* r = js(root, "reason");
                if (r && *r) {
                    size_t n = 0;
                    for (; r[n] && n + 1 < sizeof reason; n++) {
                        char c = r[n];
                        reason[n] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                     c == '-' || c == '_') ? c : '_';
                    }
                    reason[n] = 0;
                    if (!reason[0]) snprintf(reason, sizeof reason, "api");
                }
                cJSON_Delete(root);
            }
        }
        diag_trigger_async(reason);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "started", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/status")) {
        cJSON* o = cJSON_CreateObject();
        update_json_fields(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/check") && !strcmp(method, "POST")) {
        int started = update_trigger_check();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "started", started ? 1 : 0);
        update_json_fields(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/install") && !strcmp(method, "POST")) {
        int accepted = update_trigger_install();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", accepted ? 1 : 0);
        cJSON_AddBoolToObject(o, "started", accepted ? 1 : 0);
        if (!accepted) cJSON_AddStringToObject(o, "error", "no update ready to install");
        update_json_fields(o);
        respond_json(fd, accepted ? 200 : 409, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/jobs")) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        pthread_mutex_lock(&g_jobs_lock);
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].used) continue;
            cJSON_AddItemToArray(arr, job_json_locked(&g_jobs[i]));
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON_AddItemToObject(o, "jobs", arr);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/shutdown")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        slog("shutdown requested - exiting");
        usleep(150000);
        _exit(0);
    }
    if (!strcmp(path, "/api/custom-root") && !strcmp(method, "POST")) {
        {
            int busy = 0;
            pthread_mutex_lock(&g_jobs_lock);
            for (int i = 0; i < MAX_JOBS; i++) {
                int s = g_jobs[i].state;
                if (g_jobs[i].used && s != JS_DONE && s != JS_FAILED && s != JS_CANCELLED) { busy = 1; break; }
            }
            pthread_mutex_unlock(&g_jobs_lock);
            if (busy) {
                respond_err(fd, 409, "a download is running - wait for it to finish before changing the folder");
                return;
            }
        }
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        const char* raw = js(root, "path");
        char norm[512] = "";
        int clearing = 0, bad = 0;
        const char* p = raw;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) clearing = 1;
        if (clearing) {
            custom_root_set("");
            unlink(CUSTOM_ROOT_FILE);
            slog("custom root: cleared");
        } else if (custom_root_normalize(raw, norm, sizeof norm) != 0) {
            bad = 1;
        } else {
            custom_root_set(norm);
            mkdir_p(DATA_ROOT);
            char tmpf[600];
            snprintf(tmpf, sizeof tmpf, "%s.tmp", CUSTOM_ROOT_FILE);
            int saved = 0;
            FILE* f = fopen(tmpf, "wb");
            if (f) {
                size_t len = strlen(norm);
                if (fwrite(norm, 1, len, f) == len && fwrite("\n", 1, 1, f) == 1) saved = 1;
                fclose(f);
                if (saved) {
                    if (rename(tmpf, CUSTOM_ROOT_FILE) != 0) { unlink(tmpf); saved = 0; }
                } else unlink(tmpf);
            }
            if (!saved) slog("custom root: could not write %s", CUSTOM_ROOT_FILE);
            else slog("custom root: set to %s (present=%d usable=%d)", norm, emu_root_present(3), emu_root_usable(3));
        }
        cJSON_Delete(root);
        if (bad) { respond_err(fd, 400, "path must be an absolute folder path (no ..)"); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        char cur[512];
        emu_root_path(3, cur, sizeof cur);
        cJSON_AddStringToObject(o, "path", cur);
        cJSON_AddBoolToObject(o, "present", emu_root_present(3));
        cJSON_AddBoolToObject(o, "usable", emu_root_usable(3));
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/download") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        int uid = ji(root, "id", ji(root, "uid", ji(root, "wpId", 0)));
        int drive = emu_root_parse(js(root, "drive"));
        cJSON_Delete(root);
        if (drive < 0) drive = emu_default_root();
        char err[200] = {0};
        int id = create_download_job(uid, drive, err, sizeof err);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/job/", 9)) {
        int id = atoi(path + 9);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (!j) { pthread_mutex_unlock(&g_jobs_lock); respond_err(fd, 404, "no such job"); return; }
        cJSON* o = job_json_locked(j);
        pthread_mutex_unlock(&g_jobs_lock);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/cancel/", 12)) {
        int id = atoi(path + 12);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j) {
            j->cancel = 1;
            j->paused = 0;
            if (j->state == JS_QUEUED || j->state == JS_PAUSED) {
                j->state = JS_CANCELLED;
                snprintf(j->message, sizeof j->message, "Cancelled");
                j->ended_ms = now_ms();
            }
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", j != NULL);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/pause/", 11)) {
        int id = atoi(path + 11);
        int ok = 0;
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j && (j->state == JS_DOWNLOADING || j->state == JS_QUEUED || j->state == JS_RAP)) {
            j->paused = 1;
            if (j->state == JS_DOWNLOADING) j->state = JS_PAUSED;
            snprintf(j->message, sizeof j->message, "Paused");
            ok = 1;
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/resume/", 12)) {
        int id = atoi(path + 12);
        int ok = 0;
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j && j->state == JS_PAUSED) {
            j->paused = 0;
            j->state = JS_DOWNLOADING;
            snprintf(j->message, sizeof j->message, "Downloading...");
            ok = 1;
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/debug/env")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "version", SVC_VERSION);
        cJSON_AddStringToObject(o, "games", EMU_GAMES);
        cJSON_AddStringToObject(o, "exdata", EMU_EXDATA);
        cJSON_AddStringToObject(o, "gamedir", EMU_GAMEDIR);
        cJSON_AddStringToObject(o, "gamesExt0", EMU_ROOT_EXT0 "/games");
        cJSON_AddStringToObject(o, "exdataExt0", EMU_ROOT_EXT0 "/dev_hdd0/home/00000001/exdata");
        cJSON_AddStringToObject(o, "gamedirExt0", EMU_ROOT_EXT0 "/dev_hdd0/game");
        cJSON_AddStringToObject(o, "gamesExt1", EMU_ROOT_EXT "/games");
        cJSON_AddStringToObject(o, "exdataExt1", EMU_ROOT_EXT "/dev_hdd0/home/00000001/exdata");
        cJSON_AddStringToObject(o, "gamedirExt1", EMU_ROOT_EXT "/dev_hdd0/game");
        {
            char croot[512], cg[600], ce[640];
            emu_root_path(3, croot, sizeof croot);
            snprintf(cg, sizeof cg, "%s/games", croot);
            snprintf(ce, sizeof ce, "%s/dev_hdd0/home/00000001/exdata", croot);
            cJSON_AddStringToObject(o, "gamesCustom", croot[0] ? cg : "");
            cJSON_AddStringToObject(o, "exdataCustom", croot[0] ? ce : "");
            cJSON_AddBoolToObject(o, "emuCustomPresent", emu_root_present(3));
            cJSON_AddBoolToObject(o, "customDrive", emu_root_usable(3));
        }
        cJSON_AddStringToObject(o, "catalog", CATALOG_FILE);
        cJSON_AddNumberToObject(o, "gamesLoaded", g_ngames);
        cJSON_AddNumberToObject(o, "titlesLoaded", g_ngroups);
        cJSON_AddNumberToObject(o, "emuPresent", emu_any_present());
        cJSON_AddNumberToObject(o, "emuIntPresent", emu_root_present(0));
        cJSON_AddNumberToObject(o, "emuExt0Present", emu_root_present(1));
        cJSON_AddNumberToObject(o, "emuExt1Present", emu_root_present(2));
        cJSON_AddNumberToObject(o, "ext0Drive", emu_root_usable(1));
        cJSON_AddNumberToObject(o, "ext1Drive", emu_root_usable(2));
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    respond_err(fd, 404, "no such endpoint");
}

/* ------------------------------------------------------------------ http server */

static void* conn_thread(void* arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char* buf = malloc(128 * 1024);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    char* hdr_end = NULL;
    while (got < 64 * 1024) {
        ssize_t n = recv(fd, buf + got, 64 * 1024 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = 0;
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { free(buf); close(fd); return NULL; }
    size_t header_len = (size_t)(hdr_end - buf) + 4;
    size_t content_len = 0;
    char* cl = strcasestr(buf, "Content-Length:");
    if (cl && cl < hdr_end) content_len = (size_t)atol(cl + 15);
    if (content_len > 64 * 1024) content_len = 64 * 1024;
    while (got < 128 * 1024 && got < header_len + content_len) {
        ssize_t n = recv(fd, buf + got, 128 * 1024 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got < 128 * 1024 ? got : 128 * 1024 - 1] = 0;
    char method[16] = {0}, target[2048] = {0};
    sscanf(buf, "%15s %2047s", method, target);
    char* q = strchr(target, '?');
    const char* query = NULL;
    if (q) { *q = 0; query = q + 1; }
    const char* body = (got > header_len) ? buf + header_len : "";
    size_t bodylen = got > header_len ? got - header_len : 0;
    if (bodylen > content_len && content_len > 0) bodylen = content_len;
    handle_api(fd, method, target, query, body, bodylen);
    free(buf);
    close(fd);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdir_p(DATA_ROOT);
    mkdir_p(COVERS_DIR);
    mkdir_p(TMP_DIR);
    mkdir_p(UPDATE_DIR);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { slog("socket failed: %d", errno); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(SVC_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr*)&sa, sizeof sa) != 0) {
        slog("bind :%d failed: %d - another instance is already running, exiting", SVC_PORT, errno);
        close(srv);
        return 0;
    }
    if (listen(srv, 32) != 0) { slog("listen failed: %d", errno); close(srv); return 1; }

    {
        unsigned int fw = fw_version();
        char fwstr[24];
        fw_version_str(fw, fwstr, sizeof fwstr);
        slog("ps2d %s starting (firmware %s, 0x%08x)", SVC_VERSION, fwstr, fw);
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    custom_root_load();
    load_catalog();
    /* Bring back the release announced before a service restart so a prompt
       the app is still showing can be confirmed right away. */
    if (update_restore_pending()) slog("update: restored release %s from disk", g_upd_version);
    {
        pthread_t updt;
        if (pthread_create(&updt, NULL, update_loop_thread, NULL) == 0) pthread_detach(updt);
        else slog("update thread failed");
    }
    {
        pthread_t diagt;
        if (pthread_create(&diagt, NULL, diag_loop_thread, NULL) == 0) pthread_detach(diagt);
        else slog("diag thread failed");
    }
    {
        char croot[512];
        emu_root_path(3, croot, sizeof croot);
        slog("listening on :%d (internal %s present=%d | ext0 %s present=%d usable=%d | ext1 %s present=%d usable=%d | custom %s present=%d usable=%d)",
             SVC_PORT, EMU_ROOT, emu_root_present(0), EMU_ROOT_EXT0, emu_root_present(1), emu_root_usable(1),
             EMU_ROOT_EXT, emu_root_present(2), emu_root_usable(2),
             croot[0] ? croot : "(not set)", emu_root_present(3), emu_root_usable(3));
    }

    for (;;) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
        int cfd = accept(srv, (struct sockaddr*)&ca, &cl);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, (void*)(intptr_t)cfd) == 0) pthread_detach(th);
        else close(cfd);
    }
    return 0;
}
