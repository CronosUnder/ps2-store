// ActionSTORE PS2 - core: logging, helpers, API worker threads, state, cover cache.
#define _GNU_SOURCE
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>

app_t app;
job_t* g_job = NULL;
job_t* g_status_job = NULL;
job_t* g_cover_jobs[COVER_SLOTS] = {0};
job_t* g_jobs_job = NULL;
job_t* g_inst_job = NULL;
job_t* g_diag_job = NULL;
void* g_brand_tex = NULL;
int g_brand_w = 0, g_brand_h = 0;
volatile int g_running = 1;

/* ------------------------------------------------------------------ logging */

static SDL_SpinLock g_log_spin = 0;
static char g_log_path[160] = "";

static int log_write_line(const char* path, const char* line) {
    FILE* f = fopen(path, "a");
    if (!f) return 0;
    time_t t = time(NULL);
    struct tm* tm = localtime(&t);
    if (tm) fprintf(f, "[%02d:%02d:%02d] %s\n", tm->tm_hour, tm->tm_min, tm->tm_sec, line);
    else fprintf(f, "%s\n", line);
    fclose(f);
    return 1;
}

void logmsg(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    SDL_AtomicLock(&g_log_spin);
    if (!g_log_path[0]) {
        if (log_write_line(LOG_FILE, buf)) snprintf(g_log_path, sizeof g_log_path, "%s", LOG_FILE);
        else if (log_write_line(LOG_FALLBACK_FILE, buf)) snprintf(g_log_path, sizeof g_log_path, "%s", LOG_FALLBACK_FILE);
    } else {
        log_write_line(g_log_path, buf);
    }
    SDL_AtomicUnlock(&g_log_spin);
}

const char* log_path(void) { return g_log_path[0] ? g_log_path : LOG_FILE; }

/* ------------------------------------------------------------------ helpers */

void fmt_bytes(double b, char* out, size_t cap) {
    if (b < 1024.0) snprintf(out, cap, "%.0f B", b);
    else if (b < 1024.0 * 1024) snprintf(out, cap, "%.0f KB", b / 1024.0);
    else if (b < 1024.0 * 1024 * 1024) snprintf(out, cap, "%.1f MB", b / (1024.0 * 1024));
    else snprintf(out, cap, "%.2f GB", b / (1024.0 * 1024 * 1024));
}

int fmt_eta(double left_bytes, double speed, char* out, size_t cap) {
    out[0] = 0;
    if (speed <= 1.0 || left_bytes <= 0) return 0;
    int s = (int)(left_bytes / speed);
    if (s < 60) snprintf(out, cap, "%ds", s);
    else if (s < 3600) snprintf(out, cap, "%dm %02ds", s / 60, s % 60);
    else snprintf(out, cap, "%dh %02dm", s / 3600, (s % 3600) / 60);
    return 1;
}

void fmt_date(const char* iso, char* out, size_t cap) {
    out[0] = 0;
    int y = 0, m = 0, d = 0;
    if (iso && sscanf(iso, "%4d-%2d-%2d", &y, &m, &d) == 3) {
        static const char* const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        if (m >= 1 && m <= 12) snprintf(out, cap, "%d %s %d", d, mon[m - 1], y);
    }
}

void fmt_int_commas(long long n, char* out, size_t cap) {
    char raw[32];
    snprintf(raw, sizeof raw, "%lld", n < 0 ? -n : n);
    size_t len = strlen(raw);
    size_t o = 0;
    if (n < 0 && o + 1 < cap) out[o++] = '-';
    for (size_t i = 0; i < len && o + 1 < cap; i++) {
        if (i > 0 && (len - i) % 3 == 0 && o + 1 < cap) out[o++] = ',';
        out[o++] = raw[i];
    }
    out[o] = 0;
}

void mkdir_p_simple(const char* path) {
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static void load_conf(void) {
    FILE* f = fopen(CONF_FILE, "r");
    if (!f) return;
    char line[300];
    while (fgets(line, sizeof line, f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!strncmp(line, "autotest=", 9)) snprintf(app.autotest_uid, sizeof app.autotest_uid, "%s", line + 9);
        else if (!strncmp(line, "autoupdate=", 11)) app.autoupdate = atoi(line + 11) != 0;
        else if (!strncmp(line, "music=", 6)) app.music_muted = !strcmp(line + 6, "off");
    }
    fclose(f);
}

/* Rewrite CONF_FILE with the soundtrack state, keeping every other line
   (autoupdate, autotest, anything the user put there). */
void core_save_conf_music(void) {
    char lines[64][200];
    int n = 0;
    FILE* f = fopen(CONF_FILE, "r");
    if (f) {
        char line[200];
        while (n < 63 && fgets(line, sizeof line, f)) {
            char* nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0] || !strncmp(line, "music=", 6)) continue;
            snprintf(lines[n++], sizeof lines[0], "%s", line);
        }
        fclose(f);
    }
    f = fopen(CONF_FILE, "w");
    if (!f) return;
    for (int i = 0; i < n; i++) fprintf(f, "%s\n", lines[i]);
    fprintf(f, "music=%s\n", app.music_muted ? "off" : "on");
    fclose(f);
}

double now_sec(void) { return (double)SDL_GetTicks() / 1000.0; }

const char* state_text(int st) {
    switch (st) {
        case 2:
        case 1: return "In PS5SX2 games folder";
        default: return "Not downloaded";
    }
}

int job_state_code(const char* s) {
    if (!s) return 0;
    if (!strcmp(s, "queued")) return 1;
    if (!strcmp(s, "downloading")) return 2;
    if (!strcmp(s, "rap")) return 3;
    if (!strcmp(s, "done")) return 4;
    if (!strcmp(s, "failed")) return 5;
    if (!strcmp(s, "cancelled")) return 6;
    if (!strcmp(s, "paused")) return 7;
    if (!strcmp(s, "extract")) return 8;
    return 0;
}

int job_terminal(const char* s) {
    return !strcmp(s, "done") || !strcmp(s, "failed") || !strcmp(s, "cancelled");
}

int job_active_now(void) {
    return app.job_id > 0 && app.job_state[0] && !job_terminal(app.job_state);
}

/* ------------------------------------------------------------------ cover cache */

cover_entry_t* cover_find(int media) {
    for (int i = 0; i < COVER_CACHE; i++)
        if (app.covers[i].tex && app.covers[i].media == media) {
            app.covers[i].last_used = ++app.cover_tick;
            return &app.covers[i];
        }
    return NULL;
}

static void cover_put(int media, void* tex, int w, int h, void* thumb) {
    int slot = -1, oldest = 0;
    unsigned int oldest_used = 0xFFFFFFFFu;
    for (int i = 0; i < COVER_CACHE; i++) {
        if (!app.covers[i].tex) { slot = i; break; }
        if (app.covers[i].last_used < oldest_used) { oldest_used = app.covers[i].last_used; oldest = i; }
    }
    if (slot < 0) {
        slot = oldest;
        if (app.covers[slot].tex) ui_img_free(app.covers[slot].tex);
        if (app.covers[slot].thumb) SDL_FreeSurface((SDL_Surface*)app.covers[slot].thumb);
    }
    app.covers[slot].media = media;
    app.covers[slot].tex = tex;
    app.covers[slot].w = w;
    app.covers[slot].h = h;
    app.covers[slot].thumb = thumb;
    app.covers[slot].last_used = ++app.cover_tick;
    app.covers[slot].born = SDL_GetTicks() ? SDL_GetTicks() : 1u;
}

void cover_clear_all(void) {
    for (int i = 0; i < COVER_CACHE; i++) {
        if (app.covers[i].tex) ui_img_free(app.covers[i].tex);
        if (app.covers[i].thumb) SDL_FreeSurface((SDL_Surface*)app.covers[i].thumb);
        app.covers[i].tex = NULL;
        app.covers[i].thumb = NULL;
        app.covers[i].media = 0;
    }
}

int cover_is_bad(int media) {
    for (int i = 0; i < app.ncover_bad; i++)
        if (app.cover_bad[i] == media) return 1;
    return 0;
}

static void cover_mark_bad(int media) {
    if (media <= 0 || cover_is_bad(media)) return;
    if (app.ncover_bad < 64) app.cover_bad[app.ncover_bad++] = media;
}

/* ------------------------------------------------------------------ service launcher (elfldr :9021) */

static void drain_socket(int fd) {
    char tmp[256];
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (recv(fd, tmp, sizeof tmp, 0) > 0) {
    }
}

static __attribute__((noinline)) int stream_file_to_loader(const char* path, char* err, size_t errcap) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 1000) {
        snprintf(err, errcap, "payload file missing: %s", path);
        return -1;
    }
    char last[240] = {0};
    const int ports[2] = {9021, 9020};
    for (int pi = 0; pi < 2; pi++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { snprintf(err, errcap, "socket failed (%d)", errno); return -1; }
        struct timeval tv = {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned short)ports[pi]);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
            snprintf(last, sizeof last, "no ELF loader on port %d (autoload the bundled elfldr on 13.60 and below, or re-run ElNino on 14.00+ - see INSTALL.txt)", ports[pi]);
            close(fd);
            continue;
        }
        FILE* f = fopen(path, "rb");
        if (!f) { snprintf(err, errcap, "cannot open payload: %s", path); close(fd); return -1; }
        char* buf = malloc(65536);
        if (!buf) { fclose(f); close(fd); snprintf(err, errcap, "out of memory"); return -1; }
        size_t n;
        int bad = 0;
        while ((n = fread(buf, 1, 65536, f)) > 0) {
            size_t off = 0;
            while (off < n) {
                ssize_t w = send(fd, buf + off, n - off, 0);
                if (w <= 0) { bad = 1; break; }
                off += (size_t)w;
            }
            if (bad) break;
        }
        free(buf);
        fclose(f);
        if (bad) { snprintf(err, errcap, "ELF loader stopped taking the payload"); close(fd); return -1; }
        shutdown(fd, SHUT_WR);
        drain_socket(fd);
        close(fd);
        return 0;
    }
    snprintf(err, errcap, "%s", last[0] ? last : "no ELF loader on port 9021 (autoload the bundled elfldr on 13.60 and below, or re-run ElNino on 14.00+ - see INSTALL.txt)");
    return -1;
}

/* ------------------------------------------------------------------ worker thread */

static int thread_main(void* arg) {
    job_t* j = (job_t*)arg;
    char url[2200], err[256] = {0};
    http_resp r;

    if (j->kind == J_STATUS) {
        snprintf(url, sizeof url, "%s/api/status", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                j->s_catalog = jint(jget(v, "catalog"), 0);
                j->s_installed = jint(jget(v, "installed"), 0);
                j->s_ingames = jint(jget(v, "inGames"), 0);
                j->s_jobs_active = jint(jget(v, "jobsActive"), 0);
                j->s_emu = jbool(jget(v, "emu"), 0);
                j->s_emu_int = jbool(jget(v, "emuInt"), j->s_emu);
                j->s_emu_ext0 = jbool(jget(v, "emuExt0"), 0);
                j->s_ext_drive0 = jbool(jget(v, "extDrive0"), 0);
                j->s_emu_ext1 = jbool(jget(v, "emuExt1"), 0);
                j->s_ext_drive1 = jbool(jget(v, "extDrive1"), 0);
                j->s_emu_custom = jbool(jget(v, "emuCustom"), 0);
                j->s_custom_ok = jbool(jget(v, "customDrive"), 0);
                snprintf(j->s_custom_root, sizeof j->s_custom_root, "%s", jstr(jget(v, "customRoot"), ""));
                j->s_free = jnum(jget(v, "free"), 0);
                j->s_total = jnum(jget(v, "total"), 0);
                snprintf(j->s_version, sizeof j->s_version, "%s", jstr(jget(v, "version"), ""));
                snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(v, "updateState"), ""));
                snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(v, "updateVersion"), ""));
                snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(v, "updateMessage"), ""));
                snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(v, "updateNotes"), ""));
                j->s_upd_got = jnum(jget(v, "updateGot"), 0);
                j->s_upd_total = jnum(jget(v, "updateTotal"), 0);
                j->ok = 1;
                json_free(v);
            }
        }
        if (!j->ok) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "no answer from the PS2 store service");
        http_resp_free(&r);
    } else if (j->kind == J_CATS) {
        snprintf(url, sizeof url, "%s/api/categories", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                jval* arr = jget(v, "categories");
                int n = jlen(arr);
                for (int i = 0; i < n && i < 24; i++) {
                    jval* e = jat(arr, i);
                    j->c_cats[j->c_n].id = jint(jget(e, "id"), i);
                    snprintf(j->c_cats[j->c_n].name, sizeof j->c_cats[j->c_n].name, "%s", jstr(jget(e, "name"), ""));
                    j->c_cats[j->c_n].count = jint(jget(e, "count"), 0);
                    j->c_n++;
                }
                j->ok = 1;
                json_free(v);
            }
        }
        if (!j->ok) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "categories failed");
        http_resp_free(&r);
    } else if (j->kind == J_CATALOG) {
        char qenc[800] = ""; /* 256 search bytes at worst 3 URL chars each */
        if (j->s1[0]) {
            size_t o = 0;
            for (const unsigned char* p = (const unsigned char*)j->s1; *p && o + 4 < sizeof qenc; p++) {
                unsigned char c = *p;
                if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') qenc[o++] = (char)c;
                else o += (size_t)snprintf(qenc + o, sizeof qenc - o, "%%%02X", c);
            }
            qenc[o] = 0;
        }
        snprintf(url, sizeof url, "%s/api/catalog?cat=%d&offset=%d&limit=%d%s%s", SERVICE_BASE, j->a, j->offset,
                 CAT_PAGE_MAX, qenc[0] ? "&q=" : "", qenc);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                j->cat_total = jint(jget(v, "total"), 0);
                jval* arr = jget(v, "items");
                int n = jlen(arr);
                for (int i = 0; i < n && j->cat_n < CAT_PAGE_MAX; i++) {
                    jval* e = jat(arr, i);
                    cat_item_t* it = &j->cat_items[j->cat_n];
                    memset(it, 0, sizeof *it);
                    it->id = jint(jget(e, "id"), 0);
                    it->media = it->id;
                    snprintf(it->title, sizeof it->title, "%s", jstr(jget(e, "t"), ""));
                    snprintf(it->tid, sizeof it->tid, "%s", jstr(jget(e, "tid"), ""));
                    snprintf(it->region, sizeof it->region, "%s", jstr(jget(e, "r"), ""));
                    snprintf(it->date, sizeof it->date, "%s", jstr(jget(e, "d"), ""));
                    it->size = (long long)jnum(jget(e, "sz"), 0);
                    it->state = jint(jget(e, "st"), 0);
                    it->cv = jint(jget(e, "cv"), 0);
                    it->nvar = jint(jget(e, "n"), 1);
                    if (it->nvar < 1) it->nvar = 1;
                    it->dlc = jint(jget(e, "dlc"), 0);
                    j->cat_n++;
                }
                j->ok = 1;
                json_free(v);
            }
        }
        if (!j->ok) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "catalogue request failed");
        http_resp_free(&r);
    } else if (j->kind == J_COVER) {
        j->cover_media = j->a;
        snprintf(url, sizeof url, "%s/api/cover/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body && r.len > 100) {
            j->cover_buf = (unsigned char*)malloc(r.len);
            if (j->cover_buf) {
                memcpy(j->cover_buf, r.body, r.len);
                j->cover_len = r.len;
                j->ok = 1;
            }
        } else if (!j->err[0]) {
            snprintf(j->err, sizeof j->err, "%s", err[0] ? err : (r.status ? "HTTP" : "no answer"));
            /* keep the status so the app can tell a missing cover from a busy service */
            if (r.status) j->new_job_id = (int)r.status;
        }
        http_resp_free(&r);
    } else if (j->kind == J_DETAIL) {
        snprintf(url, sizeof url, "%s/api/game/%d%s", SERVICE_BASE, j->a, j->b ? "?refresh=1" : "");
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                detail_t* d = &j->detail;
                memset(d, 0, sizeof *d);
                d->id = jint(jget(v, "id"), 0);
                snprintf(d->title, sizeof d->title, "%s", jstr(jget(v, "title"), ""));
                snprintf(d->tid, sizeof d->tid, "%s", jstr(jget(v, "tid"), ""));
                snprintf(d->cid, sizeof d->cid, "%s", jstr(jget(v, "cid"), ""));
                snprintf(d->region, sizeof d->region, "%s", jstr(jget(v, "region"), ""));
                snprintf(d->date, sizeof d->date, "%s", jstr(jget(v, "date"), ""));
                snprintf(d->pkg, sizeof d->pkg, "%s", jstr(jget(v, "pkg"), ""));
                snprintf(d->rk, sizeof d->rk, "%s", jstr(jget(v, "rk"), "none"));
                snprintf(d->drive, sizeof d->drive, "%s", jstr(jget(v, "drive"), ""));
                d->disc = !strcmp(jstr(jget(v, "k"), "pkg"), "disc");
                snprintf(d->fn, sizeof d->fn, "%s", jstr(jget(v, "fn"), ""));
                d->size = (long long)jnum(jget(v, "size"), 0);
                d->state = jint(jget(v, "state"), 0);
                d->cv = jint(jget(v, "cv"), 0);
                d->dlc_n = jint(jget(v, "dlc"), 0);
                d->dlc_size = (long long)jnum(jget(v, "dlcSize"), 0);
                d->dlc_missing = jint(jget(v, "dlcMissing"), 0);
                d->uid = jint(jget(v, "uid"), d->id);
                d->vsel = jint(jget(v, "sel"), 0);
                jval* arr = jget(v, "variants");
                int n = jlen(arr);
                for (int i = 0; i < n && d->nvar < MAX_VARIANTS; i++) {
                    jval* e = jat(arr, i);
                    variant_t* vt = &d->var[d->nvar++];
                    memset(vt, 0, sizeof *vt);
                    vt->uid = jint(jget(e, "uid"), 0);
                    snprintf(vt->tid, sizeof vt->tid, "%s", jstr(jget(e, "tid"), ""));
                    snprintf(vt->cid, sizeof vt->cid, "%s", jstr(jget(e, "cid"), ""));
                    snprintf(vt->region, sizeof vt->region, "%s", jstr(jget(e, "region"), ""));
                    snprintf(vt->date, sizeof vt->date, "%s", jstr(jget(e, "date"), ""));
                    snprintf(vt->rk, sizeof vt->rk, "%s", jstr(jget(e, "rk"), ""));
                    snprintf(vt->drive, sizeof vt->drive, "%s", jstr(jget(e, "drive"), ""));
                    vt->size = (long long)jnum(jget(e, "size"), 0);
                    vt->state = jint(jget(e, "state"), 0);
                    vt->cv = jint(jget(e, "cv"), 0);
                    vt->disc = !strcmp(jstr(jget(e, "k"), "pkg"), "disc");
                    snprintf(vt->fn, sizeof vt->fn, "%s", jstr(jget(e, "fn"), ""));
                    vt->dlc = jint(jget(e, "dlc"), 0);
                    vt->dlc_size = (long long)jnum(jget(e, "dlcSize"), 0);
                    vt->dlc_missing = jint(jget(e, "dlcMissing"), 0);
                }
                if (d->nvar == 0) {
                    /* single-version service answer: the title is its own variant */
                    variant_t* vt = &d->var[0];
                    memset(vt, 0, sizeof *vt);
                    vt->uid = d->uid;
                    snprintf(vt->tid, sizeof vt->tid, "%s", d->tid);
                    snprintf(vt->cid, sizeof vt->cid, "%s", d->cid);
                    snprintf(vt->region, sizeof vt->region, "%s", d->region);
                    snprintf(vt->date, sizeof vt->date, "%s", d->date);
                    snprintf(vt->rk, sizeof vt->rk, "%s", d->rk);
                    snprintf(vt->drive, sizeof vt->drive, "%s", d->drive);
                    vt->size = d->size;
                    vt->state = d->state;
                    vt->cv = d->cv;
                    vt->disc = d->disc;
                    snprintf(vt->fn, sizeof vt->fn, "%s", d->fn);
                    vt->dlc = d->dlc_n;
                    vt->dlc_size = d->dlc_size;
                    vt->dlc_missing = d->dlc_missing;
                    d->nvar = 1;
                    d->vsel = 0;
                }
                if (d->vsel < 0 || d->vsel >= d->nvar) d->vsel = 0;
                d->valid = 1;
                j->ok = 1;
                json_free(v);
            }
        }
        if (!j->ok) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "game request failed");
        http_resp_free(&r);
    } else if (j->kind == J_START_DL) {
        snprintf(url, sizeof url, "%s/api/download", SERVICE_BASE);
        char body[256];
        snprintf(body, sizeof body, "{\"id\":%d,\"drive\":\"%s\"}", j->a,
                 j->b == 1 ? "ext1" : j->b == 2 ? "custom" : "internal");
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) == 0 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                if (r.status == 200) {
                    j->new_job_id = jint(jget(v, "id"), 0);
                    j->ok = 1;
                } else {
                    snprintf(j->err, sizeof j->err, "%s", jstr(jget(v, "error"), "could not start the download"));
                }
                json_free(v);
            }
        }
        if (!j->ok && !j->err[0]) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "could not start the download");
        http_resp_free(&r);
    } else if (j->kind == J_SET_ROOT) {
        snprintf(url, sizeof url, "%s/api/custom-root", SERVICE_BASE);
        char body[1200];
        snprintf(body, sizeof body, "{\"path\":\"%s\"}", j->s1);
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) == 0 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                if (r.status == 200) {
                    snprintf(j->s_custom_root, sizeof j->s_custom_root, "%s", jstr(jget(v, "path"), ""));
                    j->s_emu_custom = jbool(jget(v, "present"), 0);
                    j->s_custom_ok = jbool(jget(v, "usable"), 0);
                    j->ok = 1;
                } else {
                    snprintf(j->err, sizeof j->err, "%s", jstr(jget(v, "error"), "could not save the folder"));
                }
                json_free(v);
            }
        }
        if (!j->ok && !j->err[0])
            snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "could not save the folder");
        http_resp_free(&r);
    } else if (j->kind == J_JOB) {
        snprintf(url, sizeof url, "%s/api/job/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                snprintf(j->r_state, sizeof j->r_state, "%s", jstr(jget(v, "state"), ""));
                snprintf(j->r_msg, sizeof j->r_msg, "%s", jstr(jget(v, "message"), ""));
                snprintf(j->r_err, sizeof j->r_err, "%s", jstr(jget(v, "error"), ""));
                snprintf(j->r_title, sizeof j->r_title, "%s", jstr(jget(v, "title"), ""));
                snprintf(j->r_tid, sizeof j->r_tid, "%s", jstr(jget(v, "tid"), ""));
                j->r_uid = jint(jget(v, "uid"), 0);
                j->r_got = jnum(jget(v, "got"), 0);
                j->r_total = jnum(jget(v, "total"), 0);
                j->ok = 1;
                json_free(v);
            }
        }
        if (!j->ok) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "job poll failed");
        http_resp_free(&r);
    } else if (j->kind == J_JOBS) {
        snprintf(url, sizeof url, "%s/api/jobs", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                jval* arr = jget(v, "jobs");
                int n = jlen(arr);
                for (int i = 0; i < n && j->jobs_n < MAX_JOBS_UI; i++) {
                    jval* e = jat(arr, i);
                    dl_item_t* it = &j->jobs[j->jobs_n];
                    memset(it, 0, sizeof *it);
                    it->id = jint(jget(e, "id"), 0);
                    it->uid = jint(jget(e, "uid"), 0);
                    snprintf(it->title, sizeof it->title, "%s", jstr(jget(e, "title"), ""));
                    snprintf(it->tid, sizeof it->tid, "%s", jstr(jget(e, "tid"), ""));
                    snprintf(it->state, sizeof it->state, "%s", jstr(jget(e, "state"), ""));
                    snprintf(it->message, sizeof it->message, "%s", jstr(jget(e, "message"), ""));
                    snprintf(it->error, sizeof it->error, "%s", jstr(jget(e, "error"), ""));
                    it->got = jnum(jget(e, "got"), 0);
                    it->total = jnum(jget(e, "total"), 0);
                    j->jobs_n++;
                }
                j->ok = 1;
                json_free(v);
            }
        }
        http_resp_free(&r);
    } else if (j->kind == J_INSTALLED) {
        snprintf(url, sizeof url, "%s/api/installed", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                jval* arr = jget(v, "items");
                int n = jlen(arr);
                for (int i = 0; i < n && j->inst_n < MAX_INST_UI; i++) {
                    jval* e = jat(arr, i);
                    inst_item_t* it = &j->inst[j->inst_n];
                    memset(it, 0, sizeof *it);
                    it->id = jint(jget(e, "id"), 0);
                    snprintf(it->title, sizeof it->title, "%s", jstr(jget(e, "t"), ""));
                    snprintf(it->tid, sizeof it->tid, "%s", jstr(jget(e, "tid"), ""));
                    snprintf(it->region, sizeof it->region, "%s", jstr(jget(e, "r"), ""));
                    it->state = jint(jget(e, "st"), 0);
                    it->dlc = jint(jget(e, "dlc"), 0);
                    it->bytes = jnum(jget(e, "bytes"), 0);
                    j->inst_n++;
                }
                j->ok = 1;
                json_free(v);
            }
        }
        http_resp_free(&r);
    } else if (j->kind == J_REMOVE) {
        snprintf(url, sizeof url, "%s/api/remove/%d", SERVICE_BASE, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) == 0 && r.body) {
            jval* v = json_parse(r.body);
            if (v) {
                if (r.status == 200) {
                    j->ok = 1;
                    j->new_job_id = jint(jget(v, "removed"), 0);
                    j->r_got = jnum(jget(v, "bytes"), 0);
                } else {
                    snprintf(j->err, sizeof j->err, "%s", jstr(jget(v, "error"), "could not remove the game"));
                }
                json_free(v);
            }
        }
        if (!j->ok && !j->err[0]) snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "could not remove the game");
        http_resp_free(&r);
    } else if (j->kind == J_PAUSE || j->kind == J_RESUME || j->kind == J_CANCEL) {
        const char* ep = j->kind == J_PAUSE ? "pause" : j->kind == J_RESUME ? "resume" : "cancel";
        snprintf(url, sizeof url, "%s/api/%s/%d", SERVICE_BASE, ep, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200) j->ok = 1;
        http_resp_free(&r);
    } else if (j->kind == J_START_SVC) {
        const char* paths[3] = {SERVICE_ELF_APP, SERVICE_ELF_1, SERVICE_ELF_2};
        int sent = 0;
        char last[240] = {0};
        for (int i = 0; i < 3 && !sent; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            char e[240] = {0};
            if (stream_file_to_loader(paths[i], e, sizeof e) == 0) {
                sent = 1;
                snprintf(j->s1, sizeof j->s1, "ps2d.elf sent to the console loader");
            } else {
                snprintf(last, sizeof last, "%s", e);
            }
        }
        if (!sent) snprintf(j->err, sizeof j->err, "%s", last[0] ? last : "ps2d.elf is missing from /app0 and /data/homebrew/PPSA99421");
        j->ok = sent;
    } else if (j->kind == J_STOP_SVC) {
        snprintf(url, sizeof url, "%s/api/shutdown", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) == 0 && r.status == 200) j->ok = 1;
        else snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "service did not answer the shutdown request");
        http_resp_free(&r);
    } else if (j->kind == J_APPLY_UPD) {
        char e[240] = {0};
        const char* paths[4] = {UPDATER_ELF_STAGE, UPDATER_ELF_APP, UPDATER_ELF_1, UPDATER_ELF_2};
        int rc = -1;
        for (int i = 0; i < 4 && rc != 0; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            rc = stream_file_to_loader(paths[i], e, sizeof e);
            if (rc == 0) snprintf(j->s1, sizeof j->s1, "%s", paths[i]);
        }
        if (rc == 0) j->ok = 1;
        else snprintf(j->err, sizeof j->err, "%s", e[0] ? e : "cannot send updater to elfldr");
    } else if (j->kind == J_UPD_CHECK) {
        snprintf(url, sizeof url, "%s/api/update/check", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            j->ok = r.status == 200;
            if (!j->ok) snprintf(j->err, sizeof j->err, "update check HTTP %d", r.status);
            else if (r.body) {
                /* the check response is a full update status snapshot: use it
                   right away instead of waiting for the next /api/status poll */
                jval* root = json_parse(r.body);
                if (root) {
                    snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "state"), ""));
                    snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "version"), ""));
                    snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "message"), ""));
                    snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "notes"), ""));
                    j->s_upd_got = jnum(jget(root, "got"), 0);
                    j->s_upd_total = jnum(jget(root, "total"), 0);
                    json_free(root);
                }
            }
            http_resp_free(&r);
        }
    } else if (j->kind == J_UPD_INSTALL) {
        snprintf(url, sizeof url, "%s/api/update/install", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            int ok = r.status == 200;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    if (!ok) snprintf(j->err, sizeof j->err, "%s", jstr(jget(root, "error"), "service refused the update install"));
                    /* the install response also carries the fresh update snapshot */
                    snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "state"), ""));
                    snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "version"), ""));
                    snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "message"), ""));
                    snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "notes"), ""));
                    j->s_upd_got = jnum(jget(root, "got"), 0);
                    j->s_upd_total = jnum(jget(root, "total"), 0);
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok && !j->err[0]) snprintf(j->err, sizeof j->err, "service refused the update install");
        }
    } else if (j->kind == J_DIAG) {
        snprintf(url, sizeof url, "%s/api/diag/upload", SERVICE_BASE);
        char body[200];
        snprintf(body, sizeof body, "{\"reason\":\"%s\"}", j->s1[0] ? j->s1 : "app");
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) == 0) {
            j->ok = r.status == 200;
            if (!j->ok) snprintf(j->err, sizeof j->err, "diagnostics HTTP %d", r.status);
            http_resp_free(&r);
        } else {
            snprintf(j->err, sizeof j->err, "%s", err[0] ? err : "diagnostics request failed");
        }
    }
    __sync_synchronize();
    j->done = 1;
    return 0;
}

int start_job_slot(job_t** slot, job_t* j) {
    if (*slot) { free(j); return 0; }
    j->done = 0;
    *slot = j;
    SDL_Thread* th = SDL_CreateThreadWithStackSize(thread_main, "job", 512 * 1024, j);
    if (!th) { logmsg("SDL_CreateThread failed"); *slot = NULL; free(j); return 0; }
    /* Threads are joinable by default; detach them so request handles do not leak. */
    SDL_DetachThread(th);
    return 1;
}

static int start_job(job_t* j) { return start_job_slot(&g_job, j); }

/* ------------------------------------------------------------------ requests */

void trigger_catalog_reload(void) {
    app.gen++;
    app.n = 0;
    app.total = 0;
    app.offset = 0;
    app.sel = 0;
    app.top_row = 0;
    app.cat_done = 0;
    app.cat_err[0] = 0;
    app.gen_loaded = 0;
}

void request_status(void) {
    if (g_status_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_STATUS;
    app.last_status_try = SDL_GetTicks();
    start_job_slot(&g_status_job, j);
}

void request_categories(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATS;
    start_job(j);
}

void request_catalog(int offset, int append) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATALOG;
    j->a = app.cat_sel < app.ncats ? app.cats[app.cat_sel].id : 0;
    snprintf(j->s1, sizeof j->s1, "%s", app.search);
    j->offset = offset;
    j->append = append;
    j->gen = app.gen;
    if (!start_job(j)) return;
    app.cat_pending = 1;
    app.cat_pending_offset = offset;
    app.cat_pending_append = append;
}

/* Up to COVER_SLOTS covers are fetched in parallel (was one at a time): on a
   24-card screen that cuts the cover load time roughly fourfold. */
void request_cover(int media) {
    if (media <= 0) return;
    int slot = -1;
    for (int i = 0; i < COVER_SLOTS; i++) {
        if (app.cover_inflight[i] == media) return; /* already being fetched */
        if (slot < 0 && !g_cover_jobs[i] && app.cover_inflight[i] == 0) slot = i;
    }
    if (slot < 0) return; /* all slots busy */
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_COVER;
    j->a = media;
    app.cover_inflight[slot] = media;
    if (!start_job_slot(&g_cover_jobs[slot], j)) {
        app.cover_inflight[slot] = 0;
        return;
    }
    app.last_cover_req_ms = SDL_GetTicks();
}

void request_detail_ex(int id, int refresh) {
    if (g_job) { app.detail_need = id; return; }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DETAIL;
    j->a = id;
    j->b = refresh ? 1 : 0;
    if (start_job(j)) app.detail_pending = 1;
}

void request_jobs(void) {
    if (g_jobs_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOBS;
    if (start_job_slot(&g_jobs_job, j)) app.dl_pending = 1;
    app.dl_last_poll = SDL_GetTicks();
}

void request_installed(void) {
    if (g_inst_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_INSTALLED;
    if (start_job_slot(&g_inst_job, j)) app.inst_pending = 1;
    app.inst_last_poll = SDL_GetTicks();
}

void request_remove_installed(int id) {
    if (id <= 0) return;
    if (g_job) { app.rm_queued = 1; return; }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) {
        app.inst_confirm = 0;
        snprintf(app.rm_note, sizeof app.rm_note, "out of memory");
        app.rm_note_err = 1;
        app.rm_note_ms = SDL_GetTicks();
        return;
    }
    j->kind = J_REMOVE;
    j->a = id;
    if (!start_job(j)) {
        app.inst_confirm = 0;
        snprintf(app.rm_note, sizeof app.rm_note, "could not start the removal");
        app.rm_note_err = 1;
        app.rm_note_ms = SDL_GetTicks();
    }
}

void request_job_poll(void) {
    if (g_job || app.job_id <= 0) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOB;
    j->a = app.job_id;
    start_job(j);
    app.job_last_poll = SDL_GetTicks();
}

static void dispatch_ctl(int kind, int id) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = kind;
    j->a = id;
    start_job(j);
}

void request_ctl(int kind, int id) {
    int next = (app.ctl_q_tail + 1) % 8;
    if (next == app.ctl_q_head) { dispatch_ctl(kind, id); return; }
    app.ctl_q_kind[app.ctl_q_tail] = kind;
    app.ctl_q_id[app.ctl_q_tail] = id;
    app.ctl_q_tail = next;
}

int drive_from_name(const char* s) {
    if (!s) return 0;
    if (!strcmp(s, "ext1")) return 1;
    if (!strcmp(s, "custom")) return 2;
    return 0;
}

void request_set_custom_root(const char* path) {
    if (!path) return;
    if (g_job) {
        snprintf(app.pending_root, sizeof app.pending_root, "%s", path);
        app.root_save_pending = 1;
        return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_SET_ROOT;
    snprintf(j->s1, sizeof j->s1, "%s", path);
    start_job(j);
}

/* Start (or pause/resume) the download job for the selected game on the
   chosen emulator root: 0 = internal, 1 = /mnt/ext0, 2 = /mnt/ext1, 3 = custom folder. */
void start_download_on_drive(int drive) {
    if (drive < 0 || drive > 3) drive = 0;
    if (g_job) {
        app.start_dl_queued = 1;
        app.drive_sel = drive;
        return;
    }
    if (!app.online || !app.d.valid) return;
    if (drive == 1 && !app.ext_drive0_ok) {
        snprintf(app.notice, sizeof app.notice, "External drive not detected at /mnt/ext0");
        app.notice_ms = SDL_GetTicks();
        return;
    }
    if (drive == 2 && !app.ext_drive1_ok) {
        snprintf(app.notice, sizeof app.notice, "External drive not detected at /mnt/ext1");
        app.notice_ms = SDL_GetTicks();
        return;
    }
    if (drive == 3) {
        if (!app.custom_root[0]) {
            snprintf(app.notice, sizeof app.notice, "No custom folder set - press Square to type one");
            app.notice_ms = SDL_GetTicks();
            return;
        }
        if (!app.custom_ok) {
            snprintf(app.notice, sizeof app.notice, "Custom folder not reachable - press Square to change it");
            app.notice_ms = SDL_GetTicks();
            return;
        }
    }
    if (app.d.state == 2 && app.d.dlc_missing <= 0) {
        snprintf(app.notice, sizeof app.notice, "Already installed in PS5SX2");
        app.notice_ms = SDL_GetTicks();
        return;
    }
    if (job_active_now() && app.job_uid == app.d.uid) {
        request_ctl(!strcmp(app.job_state, "paused") ? J_RESUME : J_PAUSE, app.job_id);
        return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_START_DL;
    j->a = app.d.uid;
    j->b = drive;
    app.drive_last = drive;
    app.drive_sel = drive;
    const char* dst;
    if (drive == 3) dst = app.custom_root;
    else if (drive == 2) dst = "/mnt/ext1";
    else if (drive == 1) dst = "/mnt/ext0";
    else dst = "internal";
    logmsg("download: requesting uid %d onto %s (%s)", app.d.uid, dst, app.d.title);
    if (start_job(j)) app.job_uid = app.d.uid;
}

/* Cross on the detail screen: checks + pause/resume, then asks WHICH DRIVE
   (internal data partition or /mnt/ext1) before starting a new download. */
void send_start_download(void) {
    if (!app.online || !app.d.valid) return;
    if (app.d.state == 2 && app.d.dlc_missing <= 0) {
        snprintf(app.notice, sizeof app.notice, "Already installed in PS5SX2");
        app.notice_ms = SDL_GetTicks();
        return;
    }
    if (job_active_now() && app.job_uid == app.d.uid) {
        if (g_job) { app.start_dl_queued = 1; return; }
        request_ctl(!strcmp(app.job_state, "paused") ? J_RESUME : J_PAUSE, app.job_id);
        return;
    }
    if (app.d.state == 2) {
        /* installed already: only missing DLC are fetched - they must land in
           the root where the game is installed, so no picker */
        start_download_on_drive(drive_from_name(app.d.drive));
        return;
    }
    if (app.autotest_started) { /* console test hook: skip the picker, use internal */
        start_download_on_drive(0);
        return;
    }
    /* default the highlight to the drive the game already lives on, else the
       last drive the user picked this session, else internal */
    if (app.d.state > 0 && app.d.drive[0]) app.drive_sel = drive_from_name(app.d.drive);
    else app.drive_sel = app.drive_last;
    app.drive_pick = 1;
    logmsg("drive picker: opened for %s (%s, game on %s)", app.d.title, app.d.tid,
           app.d.drive[0] ? app.d.drive : "nowhere yet");
}

void request_start_service(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_START_SVC;
    app.last_svc_try = SDL_GetTicks();
    app.svc_msg[0] = 0;
    app.svc_waiting = 0;
    if (start_job(j)) app.svc_sent_ms = SDL_GetTicks();
}

void request_stop_service(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_STOP_SVC;
    start_job(j);
}

/* Ask the console service to upload a combined app+service+updater diagnostic
   report. Runs on its own slot; the service rate-limits uploads. If the
   service is down (connect failed / ps2d failed to start), the reason is
   remembered and sent once it comes online so the failure history is kept. */
void request_diag_upload(const char* reason) {
    if (!reason || !reason[0]) reason = "app";
    if (!app.online) {
        if (!app.diag_pending[0]) snprintf(app.diag_pending, sizeof app.diag_pending, "%s", reason);
        return;
    }
    if (g_diag_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DIAG;
    snprintf(j->s1, sizeof j->s1, "%s", reason);
    start_job_slot(&g_diag_job, j);
}

void request_apply_update(void) {
    if (g_job || app.upd_apply_sent) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_APPLY_UPD;
    app.upd_apply_last = SDL_GetTicks();
    start_job(j);
}

int request_update_check(void) {
    if (g_job) return 0;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return 0;
    j->kind = J_UPD_CHECK;
    return start_job(j) ? 1 : 0;
}

void request_update_install(void) {
    if (g_job || app.upd_install_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_UPD_INSTALL;
    app.upd_install_pending = 1;
    app.upd_install_at = SDL_GetTicks();
    if (!start_job(j)) app.upd_install_pending = 0;
}

/* copy the selected variant's fields into the detail header fields */
void detail_sync_selected(void) {
    detail_t* d = &app.d;
    if (d->nvar <= 0) return;
    if (d->vsel < 0) d->vsel = 0;
    if (d->vsel >= d->nvar) d->vsel = d->nvar - 1;
    variant_t* v = &d->var[d->vsel];
    d->uid = v->uid;
    snprintf(d->tid, sizeof d->tid, "%s", v->tid);
    snprintf(d->cid, sizeof d->cid, "%s", v->cid);
    snprintf(d->region, sizeof d->region, "%s", v->region);
    snprintf(d->date, sizeof d->date, "%s", v->date);
    snprintf(d->rk, sizeof d->rk, "%s", v->rk[0] ? v->rk : "none");
    snprintf(d->drive, sizeof d->drive, "%s", v->drive);
    d->size = v->size;
    d->state = v->state;
    d->disc = v->disc;
    snprintf(d->fn, sizeof d->fn, "%s", v->fn);
    d->dlc_n = v->dlc;
    d->dlc_size = v->dlc_size;
    d->dlc_missing = v->dlc_missing;
}

void detail_refresh(void) {
    if (app.screen == SCR_DETAIL && app.d.id > 0) app.detail_need = app.d.uid > 0 ? app.d.uid : app.d.id;
}

/* ------------------------------------------------------------------ consume */

/* ------------------------------------------------------------------ update helpers */

/* Break the GitHub release notes into pre-wrapped display lines so the prompt
   can scroll them without re-measuring text every frame. Light markdown
   (headings, bold/italic stars, inline code ticks) is stripped. */
static void upd_build_lines(void) {
    app.upd_nlines = 0;
    app.upd_notes_scroll = 0;
    const int maxw = 1120;
    const char* p = app.upd_notes;
    while (*p && app.upd_nlines < UPD_LINES_MAX) {
        const char* e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        char raw[UPD_LINE_LEN];
        size_t rn = (size_t)(e - p);
        if (rn >= sizeof raw) rn = sizeof raw - 1;
        memcpy(raw, p, rn);
        raw[rn] = 0;
        p = e;
        while (*p == '\n' || *p == '\r') p++;

        char clean[UPD_LINE_LEN];
        size_t cn = 0;
        int head = 0;
        const char* s = raw;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#') {
            head = 1;
            while (*s == '#') s++;
            while (*s == ' ') s++;
        }
        for (; *s && cn + 1 < sizeof clean; s++) {
            char c = *s;
            if (c == '*' || c == '`') continue;
            if (c == '\t') c = ' ';
            clean[cn++] = c;
        }
        while (cn > 0 && (clean[cn - 1] == ' ' || clean[cn - 1] == '\t')) cn--;
        clean[cn] = 0;

        int style = head ? F_MED : F_SM;
        if (!clean[0]) {
            if (app.upd_nlines > 0 && app.upd_lines[app.upd_nlines - 1][0]) {
                app.upd_lines[app.upd_nlines][0] = 0;
                app.upd_line_head[app.upd_nlines] = 0;
                app.upd_nlines++;
            }
            continue;
        }
        const char* w = clean;
        while (*w && app.upd_nlines < UPD_LINES_MAX) {
            char line[UPD_LINE_LEN];
            size_t ln = 0;
            line[0] = 0;
            while (*w) {
                while (*w == ' ') w++;
                if (!*w) break;
                const char* we = w;
                while (*we && *we != ' ') we++;
                size_t wl = (size_t)(we - w);
                if (ln + wl + 2 >= sizeof line) break;
                char cand[UPD_LINE_LEN];
                size_t cl = ln;
                if (cl) memcpy(cand, line, cl);
                if (cl) cand[cl++] = ' ';
                memcpy(cand + cl, w, wl);
                cl += wl;
                cand[cl] = 0;
                if (ln > 0 && ui_text_w(style, cand) > maxw) break;
                memcpy(line, cand, cl + 1);
                ln = cl;
                w = we;
                while (*w == ' ') w++;
            }
            if (ln == 0) break;
            snprintf(app.upd_lines[app.upd_nlines], UPD_LINE_LEN, "%s", line);
            app.upd_line_head[app.upd_nlines] = (unsigned char)(head ? 1 : 0);
            app.upd_nlines++;
        }
    }
}

/* Version compare for update announcements ("v0.2.0", "0.2.0", ...). */
static int upd_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return 0;
    while (*s && !isdigit((unsigned char)*s)) s++;
    if (!*s) return 0;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

static int upd_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    upd_parse_ver(a, va);
    upd_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

/* Retry delay for a failing update check: 15 s, 30 s, 60 s, 120 s, 240 s. */
unsigned int upd_retry_delay(int retries) {
    unsigned int d = 15000u << (retries > 4 ? 4 : (retries > 0 ? retries - 1 : 0));
    return d > 240000u ? 240000u : d;
}

/* Fold an update snapshot (from /api/status or the update endpoints) into the
   app state: opens the self-update prompt for any announced release that is
   newer than this app build, once per version. */
void apply_update_status(const char* state, const char* version, const char* msg, const char* notes,
                         double got, double total) {
    snprintf(app.upd_state, sizeof app.upd_state, "%s", state ? state : "");
    snprintf(app.upd_version, sizeof app.upd_version, "%s", version ? version : "");
    snprintf(app.upd_msg, sizeof app.upd_msg, "%s", msg ? msg : "");
    app.upd_got = got;
    app.upd_total = total;
    if (notes && notes[0]) snprintf(app.upd_notes, sizeof app.upd_notes, "%s", notes);

    unsigned int now = SDL_GetTicks();
    int is_error = !strcmp(app.upd_state, "error");
    if (is_error) {
        if (!app.upd_retry_at) app.upd_retry_at = now + upd_retry_delay(app.upd_check_retries);
    } else {
        app.upd_retry_at = 0;
        if (strcmp(app.upd_state, "checking") != 0) app.upd_check_retries = 0;
    }

    if (app.upd_consent && (!strcmp(app.upd_state, "downloading") ||
                            !strcmp(app.upd_state, "extracting") ||
                            !strcmp(app.upd_state, "ready")))
        app.upd_install_seen_active = 1;
    /* an install the user confirmed failed -> show the prompt again with the reason */
    if (app.upd_consent && is_error && (app.upd_install_sent || app.upd_install_seen_active)) {
        app.upd_consent = 0;
        app.upd_install_sent = 0;
        app.upd_install_seen_active = 0;
        app.upd_prompt_mode = 0;
        app.upd_prompt_open = 1;
        snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                 app.upd_msg[0] ? app.upd_msg : "Update failed");
        logmsg("update: install failed: %s", app.upd_action_err);
    }

    /* Only ask for a version that is newer than this app build: a stale
       console service from the previous version would otherwise announce the
       update we are already running. */
    int newer = app.upd_version[0] && upd_ver_cmp(app.upd_version, APP_VERSION) > 0;
    if ((!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "ready")) &&
        newer && strcmp(app.upd_version, app.upd_dismissed_version) != 0 &&
        !app.upd_prompt_open && !app.upd_consent) {
        snprintf(app.upd_prompt_version, sizeof app.upd_prompt_version, "%s", app.upd_version);
        app.upd_prompt_mode = 0;
        app.upd_prompt_open = 1;
        app.upd_action_err[0] = 0;
        app.upd_install_seen_active = 0;
        upd_build_lines();
        logmsg("update: prompt shown for %s (%s) notes=%d lines", app.upd_version, app.upd_state,
               app.upd_nlines);
        if (app.autoupdate) {
            /* console test hook: behave as if Cross was pressed on the prompt */
            app.upd_consent = 1;
            app.upd_prompt_mode = 1;
            app.upd_install_sent = 0;
            app.upd_install_at = 0;
            logmsg("update: autoupdate hook - auto-confirming install of %s", app.upd_prompt_version);
        }
    } else if ((!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "ready")) &&
               app.upd_version[0] && !newer) {
        static char last_ignored[64];
        if (strcmp(last_ignored, app.upd_version) != 0) {
            snprintf(last_ignored, sizeof last_ignored, "%s", app.upd_version);
            logmsg("update: ignoring %s (app is already %s)", app.upd_version, APP_VERSION);
        }
    }
}

static int g_diag_error_sent = 0;

static void diag_error_once(const char* reason) {
    if (g_diag_error_sent) return;
    g_diag_error_sent = 1;
    request_diag_upload(reason);
}

/* Delay between automatic ps2d.elf launches. The first send gets 10 s to bring
   the service up; after that the gap grows so a payload the loader accepts but
   the console cannot run does not hammer the loader every 6 s forever (the
   ElNino loader on 14.x stopped answering after ~20 rapid payloads in the logs). */
unsigned int svc_retry_gap_ms(int attempts) {
    if (attempts <= 0) return 10000u;
    if (attempts == 1) return 12000u;
    if (attempts == 2) return 20000u;
    return 40000u;
}

static int catalog_seed_present(void) {
    struct stat st;
    return stat(EGL_CATALOG, &st) == 0 && st.st_size > 1000;
}

void consume_job(job_t* j) {
    switch (j->kind) {
        case J_STATUS:
            if (j->ok) {
                int changed = !app.online;
                app.online = 1;
                app.status_fails = 0;
                app.conn_err[0] = 0;
                app.svc_err[0] = 0;
                app.svc_msg[0] = 0;
                app.svc_waiting = 0;
                app.svc_sent_ms = 0;
                app.svc_attempts = 0;
                app.catalog_count = j->s_catalog;
                app.installed_count = j->s_installed;
                app.ingames_count = j->s_ingames;
                app.jobs_active = j->s_jobs_active;
                app.emu_present = j->s_emu;
                app.emu_int = j->s_emu_int;
                app.emu_ext0 = j->s_emu_ext0;
                app.ext_drive0_ok = j->s_ext_drive0;
                app.emu_ext1 = j->s_emu_ext1;
                app.ext_drive1_ok = j->s_ext_drive1;
                app.emu_custom = j->s_emu_custom;
                app.custom_ok = j->s_custom_ok;
                snprintf(app.custom_root, sizeof app.custom_root, "%s", j->s_custom_root);
                app.free_bytes = j->s_free;
                app.total_bytes = j->s_total;
                app.free_known = j->s_total > 0;
                if (strcmp(app.svc_version, j->s_version) != 0) {
                    snprintf(app.svc_version, sizeof app.svc_version, "%s", j->s_version);
                    logmsg("service version %s", app.svc_version);
                }
                apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                    j->s_upd_got, j->s_upd_total);
                /* an app update can leave the previous service running (it is an
                   elfldr payload, not part of the title): restart it once when it
                   is OLDER than this app and nothing is downloading. If the service
                   is newer, this is an old app instance left alive by the update
                   (seen in the logs: the old app tore the new service down) - leave
                   the newer service alone. */
                if (app.svc_version[0] && strcmp(app.svc_version, APP_VERSION) != 0 && !app.svc_restart_tried) {
                    if (upd_ver_cmp(app.svc_version, APP_VERSION) < 0) {
                        if (app.jobs_active == 0 && app.ndl_active == 0 &&
                            !job_active_now() && !app.upd_apply_sent) {
                            app.svc_restart_tried = 1;
                            logmsg("service version %s != app %s - restarting the console service", app.svc_version, APP_VERSION);
                            request_stop_service();
                        }
                    } else {
                        app.svc_restart_tried = 1;
                        logmsg("service version %s is newer than app %s - leaving the service running (old app instance)", app.svc_version, APP_VERSION);
                    }
                }
                /* A service instance that started before the app copied its bundled
                   catalogue serves 0 titles until restarted (seen in the logs:
                   "catalogue: no catalog.jsonl" -> catalog 0 forever). Restart it once
                   when the catalogue file is on disk now. */
                if (app.catalog_count == 0 && !app.svc_restart_tried &&
                    app.jobs_active == 0 && app.ndl_active == 0 && !job_active_now() &&
                    !app.upd_apply_sent && catalog_seed_present()) {
                    app.svc_restart_tried = 1;
                    logmsg("service online with 0 titles but %s exists - restarting the console service", EGL_CATALOG);
                    request_stop_service();
                }
                if (changed) logmsg("service online: catalog %d installed %d inGames %d", app.catalog_count, app.installed_count, app.ingames_count);
                if (app.diag_pending[0] && !g_diag_job) {
                    char reason[40];
                    snprintf(reason, sizeof reason, "%s", app.diag_pending);
                    app.diag_pending[0] = 0;
                    request_diag_upload(reason);
                }
            } else {
                int was_online = app.online;
                if (was_online) logmsg("service offline: %s", j->err);
                app.online = 0;
                app.status_fails++;
                snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
                /* Loopback connect (61 = refused) is expected during the launch
                   handshake: the service is not listening until the loader has
                   started ps2d.elf. Only call it unreachable once a start
                   attempt failed or the service stayed away after one. */
                unsigned int nowt = SDL_GetTicks();
                int starting = app.svc_waiting && !app.svc_err[0];
                /* The loader accepted ps2d.elf but the service never answered:
                   say that plainly instead of spinning forever with no reason. */
                if (app.svc_waiting && app.svc_sent_ms && nowt - app.svc_sent_ms >= 10000u) {
                    app.svc_waiting = 0;
                    app.svc_sent_ms = 0;
                    app.svc_attempts++;
                    app.svc_msg[0] = 0;
                    snprintf(app.svc_err, sizeof app.svc_err,
                             "ps2d.elf was accepted by the ELF loader but the service did not answer within 10 s (attempt %d)",
                             app.svc_attempts);
                    logmsg("service start failed: %s", app.svc_err);
                    if (app.svc_attempts >= 2) diag_error_once("service-start-error");
                }
                if (!was_online && app.last_svc_try == 0 && app.svc_sent_ms == 0) {
                    if (app.status_fails == 1) logmsg("service not up yet - launching it");
                } else if (!was_online && !starting &&
                           (app.status_fails == 1 || app.status_fails % 20 == 0)) {
                    logmsg("service unreachable (attempt %d): %s", app.status_fails, j->err);
                }
            }
            break;
        case J_CATS:
            if (j->ok) {
                app.ncats = j->c_n;
                for (int i = 0; i < j->c_n; i++) app.cats[i] = j->c_cats[i];
                if (app.cat_sel >= app.ncats) app.cat_sel = 0;
                if (app.store_cat < 0 || app.store_cat >= app.ncats) app.store_cat = 0;
                app.cats_loaded = 1;
            }
            break;
        case J_CATALOG:
            if (j->gen == app.gen) {
                if (j->ok) {
                    if (!j->append) {
                        app.n = 0;
                        app.offset = 0;
                        app.cat_done = 0;
                    }
                    for (int i = 0; i < j->cat_n && app.n < MAX_ITEMS; i++) app.items[app.n++] = j->cat_items[i];
                    app.total = j->cat_total;
                    app.offset = j->append ? j->offset : 0;
                    app.gen_loaded = app.gen;
                    app.cat_err[0] = 0;
                    if (j->cat_n == 0 || app.n >= app.total) app.cat_done = 1;
                    if (app.reload_keep_id > 0) {
                        for (int i = 0; i < app.n; i++)
                            if (app.items[i].id == app.reload_keep_id) { app.sel = i; break; }
                        app.reload_keep_id = 0;
                    }
                    if (app.sel >= app.n) app.sel = app.n > 0 ? app.n - 1 : 0;
                    if (app.sel < 0) app.sel = 0;
                    int row = app.sel / COLS;
                    if (row < app.top_row) app.top_row = row;
                    if (row >= app.top_row + VIS_ROWS) app.top_row = row - VIS_ROWS + 1;
                    if (app.top_row < 0) app.top_row = 0;
                } else if (!j->append) {
                    snprintf(app.cat_err, sizeof app.cat_err, "%s", j->err);
                    app.gen_loaded = app.gen;
                    diag_error_once("catalog-error");
                }
            }
            app.cat_pending = 0;
            break;
        case J_COVER: {
            for (int i = 0; i < COVER_SLOTS; i++)
                if (app.cover_inflight[i] == j->a) app.cover_inflight[i] = 0;
            if (j->ok && j->cover_buf) {
                int w = 0, h = 0;
                void* tex = ui_img_load(j->cover_buf, j->cover_len, &w, &h);
                if (tex) {
                    void* th = ui_img_thumb(j->cover_buf, j->cover_len, 160);
                    cover_put(j->cover_media, tex, w, h, th);
                    if (app.cover_dbg_logged < 3) {
                        app.cover_dbg_logged++;
                        logmsg("cover %d: loaded %dx%d (%zu bytes)", j->cover_media, w, h, j->cover_len);
                    }
                } else {
                    logmsg("cover %d: decode failed (%s)", j->cover_media, SDL_GetError());
                    cover_mark_bad(j->cover_media);
                }
            } else {
                int status = j->new_job_id;
                if (status == 404) {
                    cover_mark_bad(j->cover_media);
                } else {
                    /* transient (service busy fetching / timeout): retry in 2 s */
                    app.cover_retry_at = SDL_GetTicks() + 2000;
                }
                if (app.cover_dbg_logged < 6) {
                    app.cover_dbg_logged++;
                    logmsg("cover %d: fetch failed (%s, status %d)", j->cover_media,
                           j->err[0] ? j->err : "?", status);
                }
            }
            break;
        }
        case J_DETAIL:
            app.detail_pending = 0;
            if (j->ok && j->detail.valid) {
                app.d = j->detail;
                detail_sync_selected();
                app.detail_id = j->detail.id;
            } else if (!j->ok) {
                snprintf(app.notice, sizeof app.notice, "%s", j->err[0] ? j->err : "could not load the game");
                app.notice_ms = SDL_GetTicks();
            }
            break;
        case J_START_DL:
            if (j->ok) {
                app.job_id = j->new_job_id;
                app.job_uid = app.d.uid;
                snprintf(app.job_state, sizeof app.job_state, "queued");
                app.job_msg[0] = app.job_err[0] = 0;
                app.job_got = app.job_total = app.job_speed = app.job_prev_got = 0;
                app.job_prev_ms = 0;
                app.job_last_poll = 0;
                app.job_poll_fails = 0;
                logmsg("download job %d started for uid %d (%s)", app.job_id, app.d.uid, app.d.title);
            } else {
                snprintf(app.notice, sizeof app.notice, "%s", j->err[0] ? j->err : "could not start the download");
                app.notice_ms = SDL_GetTicks();
                logmsg("download start failed: %s", app.notice);
                /* Expected refusals (the game is already in the games folder, or
                   the 12-job cap is full) are not faults - don't upload a
                   diagnostic report for them, they made up most of the error reports. */
                if (!strstr(app.notice, "already in PS5SX2 games folder") &&
                    !strstr(app.notice, "too many jobs active"))
                    diag_error_once("download-start-error");
            }
            break;
        case J_JOB: {
            if (!j->ok) { app.job_poll_fails++; break; }
            int was_terminal = job_terminal(app.job_state);
            snprintf(app.job_state, sizeof app.job_state, "%s", j->r_state);
            snprintf(app.job_msg, sizeof app.job_msg, "%s", j->r_msg);
            snprintf(app.job_err, sizeof app.job_err, "%s", j->r_err);
            unsigned int now = SDL_GetTicks();
            if (app.job_prev_ms && now > app.job_prev_ms) {
                double dt = (double)(now - app.job_prev_ms) / 1000.0;
                double dg = j->r_got - app.job_prev_got;
                if (dg >= 0 && dt > 0.05) {
                    double sp = dg / dt;
                    app.job_speed = app.job_speed > 0 ? app.job_speed * 0.55 + sp * 0.45 : sp;
                }
            }
            app.job_prev_got = j->r_got;
            app.job_prev_ms = now;
            app.job_got = j->r_got;
            app.job_total = j->r_total;
            if (strcmp(j->r_state, "downloading") != 0) app.job_speed = 0;
            if (!was_terminal && job_terminal(j->r_state)) {
                logmsg("job %d -> %s (%s)", app.job_id, j->r_state, j->r_err);
                if (app.detail_id > 0 && app.screen == SCR_DETAIL)
                    app.detail_need = app.d.uid > 0 ? app.d.uid : app.detail_id;
                app.dl_last_poll = 0;
                app.cats_last_try = 1; /* refresh the In PS5SX2 count on the next loop */
            }
            break;
        }
        case J_JOBS:
            app.dl_pending = 0;
            if (j->ok) {
                int active = 0;
                for (int i = 0; i < j->jobs_n; i++) {
                    dl_item_t* dst = &app.dl[i];
                    dl_item_t* src = &j->jobs[i];
                    unsigned int nowt = SDL_GetTicks();
                    if (dst->id == src->id && dst->prev_ms && nowt > dst->prev_ms) {
                        double dt = (double)(nowt - dst->prev_ms) / 1000.0;
                        double dg = src->got - dst->prev_got;
                        if (dg >= 0 && dt > 0.05) {
                            double sp = dg / dt;
                            src->speed = dst->speed > 0 ? dst->speed * 0.55 + sp * 0.45 : sp;
                        } else {
                            src->speed = dst->speed;
                        }
                    }
                    src->prev_got = src->got;
                    src->prev_ms = nowt;
                    if (strcmp(src->state, "downloading") != 0) src->speed = 0;
                    *dst = *src;
                    if (!job_terminal(src->state)) active++;
                }
                app.ndl = j->jobs_n;
                app.ndl_active = active;
                if (app.ndl > 0 && app.dl_sel_id == 0) app.dl_sel_id = app.dl[0].id;
                int sel_ok = 0;
                for (int i = 0; i < app.ndl; i++)
                    if (app.dl[i].id == app.dl_sel_id) sel_ok = 1;
                if (!sel_ok) app.dl_sel_id = app.ndl > 0 ? app.dl[0].id : 0;
            }
            break;
        case J_INSTALLED:
            app.inst_pending = 0;
            if (j->ok) {
                app.ninst = j->inst_n;
                for (int i = 0; i < j->inst_n; i++) app.inst[i] = j->inst[i];
                if (app.ninst > 0) {
                    int ok = 0;
                    for (int i = 0; i < app.ninst; i++)
                        if (app.inst[i].id == app.inst_sel_id) ok = 1;
                    if (!ok) app.inst_sel_id = app.inst[0].id;
                } else {
                    app.inst_sel_id = 0;
                }
            }
            break;
        case J_REMOVE:
            app.inst_confirm = 0;
            app.rm_queued = 0;
            app.inst_last_poll = 0;
            if (j->ok) {
                char fb[32];
                fmt_bytes((double)j->r_got, fb, sizeof fb);
                if (strcmp(fb, "0 B"))
                    snprintf(app.rm_note, sizeof app.rm_note, "Removed %s  ·  freed %s", app.rm_title, fb);
                else
                    snprintf(app.rm_note, sizeof app.rm_note, "Removed %s", app.rm_title);
                app.rm_note_err = 0;
                app.rm_note_ms = SDL_GetTicks();
                app.cats_last_try = 1;
                /* refresh the catalogue badges on the next visit, keeping the cursor */
                if (app.n > 0 && app.sel >= 0 && app.sel < app.n) app.reload_keep_id = app.items[app.sel].id;
                trigger_catalog_reload();
                logmsg("remove: %s from PS5SX2 (%d file(s), %s freed)", app.rm_title, j->new_job_id, fb);
                request_status();
            } else {
                snprintf(app.rm_note, sizeof app.rm_note, "%s",
                         j->err[0] ? j->err : "could not remove the game");
                app.rm_note_err = 1;
                app.rm_note_ms = SDL_GetTicks();
                logmsg("remove failed: %s", app.rm_note);
            }
            break;
        case J_PAUSE:
        case J_RESUME:
        case J_CANCEL:
            break;
        case J_START_SVC:
            if (j->ok) {
                snprintf(app.svc_msg, sizeof app.svc_msg, "%s", j->s1);
                app.svc_waiting = 1;
                logmsg("service start: %s (attempt %d)", j->s1, app.svc_attempts + 1);
            } else {
                app.svc_waiting = 0;
                app.svc_attempts++;
                app.svc_msg[0] = 0;
                snprintf(app.svc_err, sizeof app.svc_err, "%s", j->err);
                logmsg("service start failed: %s (attempt %d)", j->err, app.svc_attempts);
                /* Right after an update relaunch the ELF loader can be briefly
                   busy - the next attempt usually works. Only report a start
                   failure once a retry has also failed. */
                if (app.svc_attempts >= 2) diag_error_once("service-start-error");
            }
            app.last_status_try = 0;
            break;
        case J_STOP_SVC:
            /* the old service stopped (version mismatch after an update): bring
               the bundled one up again shortly */
            if (j->ok) {
                app.svc_restart_pending = 1;
                app.svc_restart_at = SDL_GetTicks() + 400;
                app.online = 0;
                app.status_fails = 0;
                logmsg("service stopped for restart");
            } else {
                app.svc_restart_tried = 0; /* try again later */
                logmsg("service stop request failed: %s", j->err);
            }
            break;
        case J_APPLY_UPD:
            if (j->ok) {
                app.upd_apply_sent = 1;
                app.upd_apply_at = SDL_GetTicks();
                logmsg("update: updater sent to elfldr from %s - the app will close for the install", j->s1);
            } else {
                app.upd_consent = 0;
                app.upd_prompt_mode = 0;
                app.upd_prompt_open = 1;
                snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                         j->err[0] ? j->err : "cannot send updater to elfldr");
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_apply_last = 0;
                logmsg("update: could not start updater: %s", j->err);
                diag_error_once("update-error");
            }
            break;
        case J_UPD_CHECK:
            if (j->ok) {
                logmsg("update: check requested (%s%s%s)", j->s_upd_state[0] ? j->s_upd_state : "no state",
                       j->s_upd_version[0] ? " " : "", j->s_upd_version);
                if (j->s_upd_state[0])
                    apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                        j->s_upd_got, j->s_upd_total);
            } else {
                logmsg("update: check request failed: %s", j->err);
                if (!app.upd_retry_at) app.upd_retry_at = SDL_GetTicks() + upd_retry_delay(app.upd_check_retries);
            }
            break;
        case J_UPD_INSTALL:
            app.upd_install_pending = 0;
            if (j->ok) {
                app.upd_install_sent = 1;
                app.upd_install_at = SDL_GetTicks();
                logmsg("update: install requested for %s", app.upd_prompt_version);
                if (j->s_upd_state[0])
                    apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                        j->s_upd_got, j->s_upd_total);
                else if (!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "checking") || !app.upd_state[0]) {
                    /* the service accepted the request; treat it as downloading until
                       /api/status reports the real state, so the app does not send
                       the install POST again on every loop iteration */
                    snprintf(app.upd_state, sizeof app.upd_state, "downloading");
                    snprintf(app.upd_msg, sizeof app.upd_msg, "Downloading update");
                    snprintf(app.upd_version, sizeof app.upd_version, "%s", app.upd_prompt_version);
                }
            } else {
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
                app.upd_prompt_open = 1;
                snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                         j->err[0] ? j->err : "install request failed");
                logmsg("update: install request failed: %s", j->err);
                diag_error_once("update-error");
            }
            break;
        case J_DIAG:
            if (j->ok) logmsg("diagnostics upload requested (%s)", j->s1[0] ? j->s1 : "app");
            else logmsg("diagnostics upload request failed: %s", j->err);
            break;
        case J_SET_ROOT:
            if (j->ok) {
                snprintf(app.custom_root, sizeof app.custom_root, "%s", j->s_custom_root);
                app.emu_custom = j->s_emu_custom;
                app.custom_ok = j->s_custom_ok;
                logmsg("custom folder: %s (ps5sx3=%d usable=%d)",
                       app.custom_root[0] ? app.custom_root : "(cleared)", app.emu_custom, app.custom_ok);
                if (!app.custom_root[0]) {
                    snprintf(app.notice, sizeof app.notice, "Custom folder cleared");
                } else if (!app.custom_ok) {
                    snprintf(app.notice, sizeof app.notice, "Folder not reachable - check the path");
                } else if (app.emu_custom) {
                    snprintf(app.notice, sizeof app.notice, "Custom folder saved - PS5SX2 detected");
                } else {
                    snprintf(app.notice, sizeof app.notice, "Custom folder saved - PS5SX2 data will be created");
                }
                app.notice_ms = SDL_GetTicks();
                app.last_status_try = 0;
            } else {
                snprintf(app.notice, sizeof app.notice, "%s",
                         j->err[0] ? j->err : "could not save the custom folder");
                app.notice_ms = SDL_GetTicks();
                logmsg("custom folder: failed: %s", j->err);
            }
            break;
        default:
            break;
    }
}

/* ------------------------------------------------------------------ catalog seed & cover prefetch */

static void seed_catalog_if_needed(void) {
    const char* dst = EGL_CATALOG;
    struct stat st;
    long long dst_size = (stat(dst, &st) == 0) ? (long long)st.st_size : -1;
    const char* srcs[2] = {"/app0/catalog.jsonl", "/data/homebrew/PPSA99421/catalog.jsonl"};
    /* Reseed whenever the bundled catalogue differs from the live copy (size
       check) so an app update that ships a new catalogue replaces the old one. */
    const char* src = NULL;
    for (int i = 0; i < 2 && !src; i++) {
        struct stat sst;
        if (stat(srcs[i], &sst) == 0 && sst.st_size > 1000 && (long long)sst.st_size != dst_size) src = srcs[i];
    }
    if (!src) {
        if (dst_size < 1000) logmsg("catalog seed: no bundled catalogue at /app0/catalog.jsonl");
        return;
    }
    {
        FILE* in = fopen(src, "rb");
        if (in) {
            char tmp[400];
            snprintf(tmp, sizeof tmp, "%s.tmp", dst);
            FILE* out = fopen(tmp, "wb");
            if (!out) {
                fclose(in);
                logmsg("catalog seed: cannot write %s (errno %d)", tmp, errno);
                return;
            }
            char* buf = malloc(65536);
            size_t n;
            long long total = 0;
            int bad = buf == NULL;
            while (!bad && (n = fread(buf, 1, 65536, in)) > 0) {
                if (fwrite(buf, 1, n, out) != n) bad = 1;
                else total += (long long)n;
            }
            free(buf);
            fclose(in);
            if (fclose(out) != 0) bad = 1;
            if (bad || total < 1000) {
                remove(tmp);
                logmsg("catalog seed: copy from %s failed (got %lld bytes)", src, total);
                return;
            }
            if (rename(tmp, dst) != 0) {
                remove(tmp);
                logmsg("catalog seed: rename to %s failed (errno %d)", dst, errno);
                return;
            }
            logmsg("catalog seed: copied %s -> %s (%lld bytes)", src, dst, total);
            return;
        }
    }
    logmsg("catalog seed: no bundled catalogue at /app0/catalog.jsonl");
}

void update_cover_prefetch(void) {
    if (!app.online) return;
    int free_slot = 0;
    for (int i = 0; i < COVER_SLOTS; i++)
        if (!g_cover_jobs[i] && app.cover_inflight[i] == 0) free_slot = 1;
    if (!free_slot) return;
    unsigned int now = SDL_GetTicks();
    if (app.cover_retry_at && (int)(now - app.cover_retry_at) < 0) return;
    if (app.screen == SCR_DETAIL) {
        if (app.d.id > 0 && app.d.cv && !cover_find(app.d.id) && !cover_is_bad(app.d.id)) request_cover(app.d.id);
        return;
    }
    if (app.screen != SCR_CATALOG) return;
    int first = app.top_row * COLS;
    int last = first + VIS_ROWS * COLS;
    if (last > app.n) last = app.n;
    if (app.sel >= 0 && app.sel < app.n) {
        cat_item_t* it = &app.items[app.sel];
        if (it->cv && it->media > 0 && !cover_find(it->media) && !cover_is_bad(it->media)) request_cover(it->media);
    }
    for (int i = first; i < last; i++) {
        cat_item_t* it = &app.items[i];
        if (it->cv && it->media > 0 && !cover_find(it->media) && !cover_is_bad(it->media)) request_cover(it->media);
    }
}

void drain_slot(job_t** slot) {
    if (*slot && (*slot)->done) {
        job_t* done_job = *slot;
        *slot = NULL;
        __sync_synchronize();
        if (done_job->kind == J_COVER) {
            /* consume_job clears the matching cover_inflight entry */
        }
        consume_job(done_job);
        if (done_job->cover_buf) free(done_job->cover_buf);
        free(done_job);
    }
}

void core_load_conf(void) { load_conf(); }
void core_seed_catalog(void) { seed_catalog_if_needed(); }

void core_run_ctl_queue(void) {
    while (!g_job && app.ctl_q_head != app.ctl_q_tail) {
        int k = app.ctl_q_kind[app.ctl_q_head];
        int id = app.ctl_q_id[app.ctl_q_head];
        app.ctl_q_head = (app.ctl_q_head + 1) % 8;
        dispatch_ctl(k, id);
    }
}

void core_autotest(void) {
    if (!app.autotest_uid[0] || !app.online || !app.cats_loaded || app.autotest_started || g_job) return;
    app.autotest_started = 1;
    memset(&app.d, 0, sizeof app.d);
    app.d.id = atoi(app.autotest_uid);
    app.screen = SCR_DETAIL;
    app.detail_id = app.d.id;
    app.detail_need = app.d.id;
    logmsg("autotest: opening uid %d", app.d.id);
}
