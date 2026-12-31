// ActionSTORE PS2 - native PS5 store app (PPSA99421) - shared declarations.
//
// The TV front-end for the PS2 disc catalogue (vimm.net PS2 Vault + romspedia,
// built by catalog/build_catalog.mjs). The bundled service payload (ps2d.elf,
// started through the console ELF loader) serves the catalogue and downloads a
// game's archive, extracts the disc image and drops it straight into the
// PS5SX2 emulator's games folder, on the drive the user picks:
//   internal: /data/PCSX2/games/<name>.iso (or .bin / .img / .chd / .cso / .zso)
//   external ext0: /mnt/ext0/PCSX2/games/<name>.iso
//   external ext1: /mnt/ext1/PCSX2/games/<name>.iso
// PS5SX2 picks the new disc up from its games folder on the next start.
#pragma once
#include <SDL2/SDL.h>
#include <stdint.h>
#include <stddef.h>

#include "ui.h"
#include "net.h"
#include "json.h"
#include "audio.h"
#include "brand_ps2.h"

#define APP_VERSION "0.3.0"
#define SERVICE_BASE "http://127.0.0.1:34283"
/* The title's own package is mounted read-only at /app0 on every loader, so
   the bundled payloads live there. /data is only visible inside the sandbox
   when the loader mounts it; keep those paths as fallbacks. */
#define SERVICE_ELF_APP "/app0/ps2d.elf"
#define SERVICE_ELF_1 "/data/homebrew/PPSA99421/ps2d.elf"
#define SERVICE_ELF_2 "/data/ps2store/ps2d.elf"
/* updater.elf (self-update): prefer the one that came with the downloaded
   release - the installed package's own updater.elf is the previous version. */
#define UPDATER_ELF_STAGE "/data/ps2store/update/stage/PPSA99421/updater.elf"
#define UPDATER_ELF_APP "/app0/updater.elf"
#define UPDATER_ELF_1 "/data/homebrew/PPSA99421/updater.elf"
#define UPDATER_ELF_2 "/data/ps2store/updater.elf"
#define CONF_FILE "/data/ps2store.conf"
#define LOG_FILE "/data/ps2store/app.log"
#define LOG_FALLBACK_DIR "/download0/ps2store"
#define LOG_FALLBACK_FILE LOG_FALLBACK_DIR "/app.log"
#define EGL_ROOT "/data/ps2store"
#define EGL_CATALOG EGL_ROOT "/catalog.jsonl"

/* self-update prompt */
#define UPD_NOTES_MAX 8192
#define UPD_LINES_MAX 160
#define UPD_LINE_LEN 256
#define UPD_VIS_LINES 13

/* denser poster wall: 8 x 3 = 24 games per screen (was 6 x 2 = 12) */
#ifndef COLS
#define COLS 8
#endif
#ifndef VIS_ROWS
#define VIS_ROWS 3
#endif
#define PAGE_SIZE 72
#define MAX_ITEMS 12288
#define CAT_PAGE_MAX 72
#define PREFETCH_ITEMS 24
#define COVER_CACHE 96
#define COVER_SLOTS 4
#define MAX_JOBS_UI 12
#define MAX_INST_UI 64
#define MAX_VARIANTS 24

/* layout: full-width top bar with horizontal tabs + category pills */
#define CX 100
#define CR 1820
#define CW (CR - CX)
#define TOPBAR_H 100

/* ------------------------------------------------------------------ colors
   Action Man: black layers, white type, fire-orange accent and chrome
   silver - taken from the title icon. */
#define C_BG0     0xFF050506u
#define C_BG1     0xFF0C0C10u
#define C_PANEL   0xFF151518u
#define C_PANEL2  0xFF1F1F24u
#define C_LINE    0x24FFFFFFu
#define C_LINE2   0x14FFFFFFu
#define C_TEXT    0xFFF4F4F4u
#define C_TEXT2   0xFFD0D0D0u
#define C_TEXT3   0xFFA1A1A1u
#define C_MUTED   0xFF6C6C76u
#define C_FIELD   0x14FFFFFFu
#define C_FIELD_OPEN 0x24FFFFFFu
#define C_WHITE   0xFFF4F4F4u
#define C_DARK    0xFF080808u
#define C_ACCENT  0xFFFF7A1Au   /* Action Man fire-orange */
#define C_ACCENT2 0xFFFFB057u   /* light orange */
#define C_SILVER  0xFFC7CEDBu   /* chrome silver */
#define C_GREEN   0xFF46D6B0u
#define C_AMBER   0xFFF5C451u
#define C_RED     0xFFFF5D6Cu

/* ------------------------------------------------------------------ types */

typedef struct {
    int id;      /* title (group) id */
    int media;   /* cover key = id */
    char title[220];
    char tid[16];
    char region[48]; /* one or several regions: "US", "US Β· EU", ... */
    char date[12];
    long long size;
    int nvar;    /* regional versions bundled in this title */
    int state;   /* 0 none, 1 in PS5SX2 games folder, 2 installed */
    int cv;
    int dlc;     /* DLC add-ons available for this title */
} cat_item_t;

typedef struct {
    int uid;         /* variant uid (what /api/download takes) */
    char tid[16], cid[80], region[12], date[12], rk[8];
    char drive[8];   /* emulator root holding it: "internal", "ext1" or "" */
    long long size;
    int state;
    int cv;
    int disc;        /* 1 = disc/archive source (download -> extract -> games folder) */
    char fn[160];    /* disc: games-folder name */
    int dlc, dlc_missing;
    long long dlc_size;
} variant_t;

typedef struct {
    int id;   /* title (group) id */
    int uid;  /* selected variant uid */
    int vsel, nvar;
    variant_t var[MAX_VARIANTS];
    /* fields of the SELECTED variant (kept in sync when vsel changes) */
    char title[220], tid[16], cid[80], region[12], date[12], pkg[640], rk[8];
    char drive[8];   /* emulator root holding the selected variant */
    long long size;
    int state, cv;
    int disc;        /* 1 = disc/archive source (vimm / ps3-roms / romspedia) */
    char fn[160];    /* disc: games-folder name (folder, or stem for .iso / .pkg) */
    int dlc_n;           /* DLC add-ons listed for the selected version */
    long long dlc_size;  /* their combined size */
    int dlc_missing;     /* how many of them are not in the games folder yet */
    int valid; /* 1 once GET /api/game answered; 0 = stub from the catalogue card */
} detail_t;

typedef struct {
    int media;
    void* tex;
    int w, h;
    void* thumb; /* small ABGR8888 SDL_Surface* for the cached ambient backdrop */
    unsigned int last_used;
    unsigned int born;
} cover_entry_t;

typedef struct {
    int id, uid;
    char title[220];
    char tid[16];
    char state[24];
    char message[260];
    char error[260];
    double got, total;
    double prev_got;
    unsigned int prev_ms;
    double speed;
} dl_item_t;

typedef struct {
    int id;           /* catalogue group id */
    char title[220];
    char tid[16];
    char region[48];
    int state;        /* 1 = in PS5SX2 games folder, 2 = installed */
    int dlc;          /* DLC add-ons available for this title */
    double bytes;     /* on-disk size of its packages */
} inst_item_t;

typedef struct {
    int id;
    char name[48];
    int count;
} category_t;

typedef enum {
    J_NONE = 0, J_STATUS, J_CATS, J_CATALOG, J_COVER, J_DETAIL, J_START_DL, J_JOB, J_JOBS,
    J_PAUSE, J_RESUME, J_CANCEL, J_START_SVC, J_STOP_SVC, J_APPLY_UPD, J_UPD_CHECK, J_UPD_INSTALL,
    J_INSTALLED, J_REMOVE, J_DIAG, J_SET_ROOT
} jkind_t;

typedef struct job {
    int kind;
    int a, b, c;       /* params: a = id/media/uid, b = offset/refresh flag, c = gen */
    int gen, append, offset;
    char s1[256];      /* search query / info text */

    volatile int done;
    int ok;
    char err[256];

    /* status */
    int s_catalog, s_installed, s_ingames, s_jobs_active, s_emu;
    int s_emu_int, s_emu_ext0, s_ext_drive0, s_emu_ext1, s_ext_drive1;
    int s_emu_custom, s_custom_ok;
    char s_custom_root[256];
    char s_version[24];
    double s_free, s_total;
    char s_upd_state[24], s_upd_version[64], s_upd_msg[200];
    char s_upd_notes[UPD_NOTES_MAX];
    double s_upd_got, s_upd_total;

    /* categories */
    category_t c_cats[24];
    int c_n;

    /* catalog */
    int cat_total, cat_n;
    cat_item_t cat_items[CAT_PAGE_MAX];

    /* cover */
    int cover_media;
    unsigned char* cover_buf;
    size_t cover_len;

    /* detail */
    detail_t detail;

    /* start/download response */
    int new_job_id;

    /* job poll */
    char r_state[24], r_msg[260], r_err[260], r_title[220], r_tid[16];
    double r_got, r_total;
    int r_uid;

    /* jobs list */
    dl_item_t jobs[MAX_JOBS_UI];
    int jobs_n;

    /* installed in PS5SX2 list */
    inst_item_t inst[MAX_INST_UI];
    int inst_n;
} job_t;

enum { SCR_CATALOG = 0, SCR_DETAIL = 1, SCR_DOWNLOADS = 2 };

typedef struct {
    int screen;
    int online;
    int status_fails;
    char conn_err[200];
    char svc_msg[200];
    char svc_err[240];
    unsigned int last_status_try, last_svc_try;
    unsigned int svc_sent_ms;
    char svc_version[24];

    /* status */
    int catalog_count, installed_count, ingames_count, jobs_active, emu_present;
    int emu_int, emu_ext0, emu_ext1;   /* PS5SX2 found in internal / ext0 / ext1 roots */
    int ext_drive0_ok;     /* service sees /mnt/ext0 (first external drive mounted) */
    int ext_drive1_ok;     /* service sees /mnt/ext1 (second external drive mounted) */
    int emu_custom;         /* PS5SX2 found in the custom folder */
    int custom_ok;          /* the custom folder's mount is reachable */
    char custom_root[256];  /* custom PS5SX2 PCSX2 root reported by the service */
    char custom_edit[256];  /* path being typed in the custom folder dialog */
    int kb_path;            /* the in-app fallback keyboard is editing a path */
    int root_save_pending;
    char pending_root[256];
    double free_bytes, total_bytes;
    int free_known;

    /* download destination chooser (opened by Cross on the detail screen) */
    int drive_pick;         /* chooser overlay open */
    int drive_sel;          /* highlighted choice: 0 internal, 1 ext0, 2 ext1, 3 custom */
    int drive_last;         /* last confirmed choice this session */

    /* categories */
    category_t cats[24];
    int ncats, cats_loaded, cats_last_try;
    int cat_sel;
    int store_cat; /* genre pill remembered for the STORE tab (never In PS5SX2) */

    /* catalogue */
    int gen, gen_loaded;
    int total, offset, n;
    cat_item_t items[MAX_ITEMS];
    int sel, top_row;
    int cat_pending, cat_pending_offset, cat_pending_append;
    int cat_done;
    char cat_err[200];
    int reload_keep_id;

    /* search: 63 IME characters can take up to 4 UTF-8 bytes each */
    char search[256];
    char search_edit[256];
    int search_open;        /* in-app fallback keyboard overlay (native IME refused) */
    int search_kr, search_kc;
    int ime_open;           /* native PS5 IME dialog is up (libSceImeDialog) */
    int ime_polls, ime_seen_running;
    int ime_for_path;       /* the IME dialog is editing the custom folder path */

    /* covers */
    cover_entry_t covers[COVER_CACHE];
    unsigned int cover_tick;
    int cover_pending_media;
    int cover_bad[64];
    int ncover_bad;
    unsigned int last_cover_req_ms;
    unsigned int cover_retry_at; /* transient cover failure: wait before retrying */
    int cover_dbg_logged;
    int cover_inflight[COVER_SLOTS]; /* media id currently being fetched, 0 = slot free */

    /* detail */
    detail_t d;
    int detail_pending;
    int detail_need;
    int detail_id;
    char notice[200];
    unsigned int notice_ms;

    /* active download job (followed from the detail screen) */
    int job_id;
    int job_uid;
    char job_state[24];
    char job_msg[260];
    char job_err[260];
    double job_got, job_total, job_speed, job_prev_got;
    unsigned int job_prev_ms;
    unsigned int job_last_poll;
    int job_poll_fails;
    int start_dl_queued;

    /* downloads list */
    dl_item_t dl[MAX_JOBS_UI];
    int ndl;
    int ndl_active;
    int dl_pending;
    unsigned int dl_last_poll;
    int dl_sel_id;

    /* installed list (service /api/installed, kept for status/diagnostics) */
    inst_item_t inst[MAX_INST_UI];
    int ninst;
    int inst_pending;
    unsigned int inst_last_poll;
    int inst_sel_id;
    /* removal confirmation, opened from the In PS5SX2 category in the Store */
    int inst_confirm; /* 0 none, 1 confirm remove, 2 removal in flight */
    int rm_queued;
    int rm_id;
    char rm_title[220];
    char rm_tid[16];
    char rm_note[220];
    int rm_note_err;
    unsigned int rm_note_ms;

    /* ctl queue */
    int ctl_q_kind[8];
    int ctl_q_id[8];
    int ctl_q_head, ctl_q_tail;

    char autotest_uid[16];
    int autotest_started;
    int music_muted; /* soundtrack muted (R3 / the top-right button); persisted in CONF_FILE */
    unsigned int music_note_ms; /* ticks of the last mute toggle (top-bar flash) */
    int autoupdate; /* /data/ps2store.conf autoupdate=1: confirm the update prompt automatically (console test hook) */
    unsigned int last_cover_prefetch_ms;

    /* service version mismatch: restart the elfldr-spawned service once */
    int svc_restart_tried, svc_restart_pending;
    unsigned int svc_restart_at;

    /* service launch state: ps2d.elf accepted by the loader but not yet answering,
       and consecutive failed launches (drives the retry backoff + error text) */
    int svc_waiting;
    int svc_attempts;

    /* diagnostics upload queued while the service was unreachable */
    char diag_pending[40];

    /* auto-update (service stages, app applies through updater.elf) */
    char upd_state[24], upd_version[64], upd_msg[200];
    char upd_notes[UPD_NOTES_MAX];
    double upd_got, upd_total;
    unsigned int upd_apply_last;
    unsigned int upd_apply_at;
    int upd_apply_sent;
    int upd_apply_retries; /* updater sent again when the app was not restarted */
    unsigned int upd_install_at;
    int upd_check_sent;
    char upd_dismissed_version[64];
    int upd_prompt_open, upd_prompt_mode; /* 0 = ask, 1 = installing */
    char upd_prompt_version[64];
    int upd_notes_scroll, upd_nlines;
    char upd_lines[UPD_LINES_MAX][UPD_LINE_LEN];
    unsigned char upd_line_head[UPD_LINES_MAX];
    char upd_action_err[200];
    int upd_consent, upd_install_sent, upd_install_pending, upd_install_seen_active;
    unsigned int upd_check_at;
    unsigned int upd_retry_at;
    int upd_check_retries;
} app_t;

extern app_t app;
extern job_t* g_job;
extern job_t* g_status_job;
extern job_t* g_cover_jobs[COVER_SLOTS];
extern job_t* g_jobs_job;
extern job_t* g_inst_job;
extern job_t* g_diag_job;
extern void* g_brand_tex;
extern int g_brand_w, g_brand_h;
extern volatile int g_running;
extern int g_hits[16];

/* core.c */
void logmsg(const char* fmt, ...);
const char* log_path(void);
void fmt_bytes(double b, char* out, size_t cap);
int fmt_eta(double left_bytes, double speed, char* out, size_t cap);
void fmt_date(const char* iso, char* out, size_t cap);
void fmt_int_commas(long long n, char* out, size_t cap);
void mkdir_p_simple(const char* path);
double now_sec(void);
const char* state_text(int st);
int job_state_code(const char* s);
int job_terminal(const char* s);
int job_active_now(void);
void trigger_catalog_reload(void);
void request_status(void);
void request_categories(void);
void request_catalog(int offset, int append);
void request_cover(int media);
void request_detail_ex(int id, int refresh);
void request_jobs(void);
void request_installed(void);
void request_remove_installed(int id);
void request_job_poll(void);
void request_diag_upload(const char* reason);
void request_ctl(int kind, int id);
void send_start_download(void);
void start_download_on_drive(int drive);
void request_set_custom_root(const char* path);
int drive_from_name(const char* s);
void request_start_service(void);
void search_apply(void);
void search_close(void);
void update_cover_prefetch(void);
int start_job_slot(job_t** slot, job_t* j);
void consume_job(job_t* j);
void drain_slot(job_t** slot);
cover_entry_t* cover_find(int media);
int cover_is_bad(int media);
void cover_clear_all(void);
void core_load_conf(void);
void core_save_conf_music(void);
void core_seed_catalog(void);
void core_run_ctl_queue(void);
void core_autotest(void);
void detail_sync_selected(void);
void detail_refresh(void);

/* auto-update (core.c) */
void apply_update_status(const char* state, const char* version, const char* msg, const char* notes,
                         double got, double total);
int request_update_check(void);
void request_update_install(void);
void request_apply_update(void);
void request_stop_service(void);
unsigned int upd_retry_delay(int retries);
unsigned int svc_retry_gap_ms(int attempts);

/* draw.c */
void draw_catalog(void);
void draw_detail(void);
void draw_downloads(void);
void draw_search_overlay(void);
void draw_service_starting(void);
void draw_update_prompt(void);
void draw_drive_picker(void);

/* input.c */
void pad_open(void);
void input_update(Uint32 now);
void handle_global_input(void);
void pump_events(void);
void handle_catalog_input(void);
void handle_detail_input(void);
void handle_downloads_input(void);
void handle_search_input(void);
void handle_update_prompt_input(void);
void handle_drive_picker_input(void);
void search_open_overlay(void);
void search_open_dialog(void);
void path_open_dialog(void);
void search_ime_poll(void);
int ime_preload(void);
void open_detail_for_selected(void);
