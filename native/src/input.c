// ActionSTORE PS2 - controller / keyboard input, native PS5 search keyboard (IME dialog),
// in-app fallback keyboard, screen actions.
#define _GNU_SOURCE
#include "app.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

enum {
    PB_A = 0, PB_B, PB_X, PB_Y,
    PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT,
    PB_L1, PB_R1, PB_L2, PB_R2, PB_START, PB_L3, PB_R3,
    PB_COUNT
};

static SDL_GameController* g_pad = NULL;
static int g_prev[PB_COUNT];
static Uint32 g_hold_start[PB_COUNT];
static Uint32 g_last_rep[PB_COUNT];
int g_hits[16];

static int pad_raw(int b) {
    if (!g_pad) return 0;
    switch (b) {
        case PB_A: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_A);
        case PB_B: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_B);
        case PB_X: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_X);
        case PB_Y: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_Y);
        case PB_UP: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_UP);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) < -14000;
            return d || a;
        }
        case PB_DOWN: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) > 14000;
            return d || a;
        }
        case PB_LEFT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) < -14000;
            return d || a;
        }
        case PB_RIGHT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) > 14000;
            return d || a;
        }
        case PB_L1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
        case PB_R1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        case PB_L2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
        case PB_R2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
        case PB_START: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_START);
        case PB_L3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSTICK);
        case PB_R3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    }
    return 0;
}

void pad_open(void) {
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++) {
        if (!g_pad && SDL_IsGameController(i)) g_pad = SDL_GameControllerOpen(i);
    }
    if (g_pad) logmsg("pad opened: %s", SDL_GameControllerName(g_pad));
    else logmsg("no game controller opened");
}

void input_update(Uint32 now) {
    SDL_GameControllerUpdate();
    for (int b = 0; b < PB_COUNT; b++) {
        int v = pad_raw(b);
        if (v && !g_prev[b]) {
            g_hits[b] = 1;
            g_hold_start[b] = now;
            g_last_rep[b] = now;
        } else if (v && g_prev[b] && (b == PB_UP || b == PB_DOWN || b == PB_LEFT || b == PB_RIGHT)) {
            if (now - g_hold_start[b] > 420 && now - g_last_rep[b] > 105) {
                g_hits[b] = 1;
                g_last_rep[b] = now;
            }
        }
        g_prev[b] = v;
    }
}

/* ---- search ---- */
static const char* const KB_ROWS[4][10] = {
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
    {"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P"},
    {"A", "S", "D", "F", "G", "H", "J", "K", "L", "-"},
    {"Z", "X", "C", "V", "B", "N", "M", ".", "'", "DEL"},
};
/* path keyboard (in-app fallback): lowercase + '/' for folder paths */
static const char* const KB_PATH_ROWS[4][10] = {
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
    {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j"},
    {"k", "l", "m", "n", "o", "p", "q", "r", "s", "t"},
    {"u", "v", "w", "x", "y", "z", "/", "_", "-", "DEL"},
};

static void search_append(const char* s) {
    if (!s || !*s) return;
    size_t cur = strlen(app.search_edit);
    for (const unsigned char* p = (const unsigned char*)s; *p && cur + 1 < sizeof app.search_edit; p++) {
        unsigned char c = *p;
        if (c < 0x20) continue;
        if (!app.kb_path && c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        app.search_edit[cur++] = (char)c;
    }
    app.search_edit[cur] = 0;
}

static void search_backspace(void) {
    size_t n = strlen(app.search_edit);
    if (!n) return;
    n--;
    while (n > 0 && ((unsigned char)app.search_edit[n] & 0xC0) == 0x80) n--;
    app.search_edit[n] = 0;
}

void search_close(void) {
    app.search_open = 0;
    app.kb_path = 0;
    SDL_StopTextInput();
}

static void custom_edit_apply(void);

void search_apply(void) {
    if (app.kb_path) {
        app.kb_path = 0;
        app.search_open = 0;
        SDL_StopTextInput();
        snprintf(app.custom_edit, sizeof app.custom_edit, "%s", app.search_edit);
        custom_edit_apply();
        return;
    }
    char* s = app.search_edit;
    while (*s == ' ') s++;
    size_t n = strlen(s);
    while (n > 0 && s[n - 1] == ' ') s[--n] = 0;
    snprintf(app.search, sizeof app.search, "%s", s);
    app.search_open = 0;
    SDL_StopTextInput();
    if (app.search[0]) { app.cat_sel = 0; app.store_cat = 0; }
    app.reload_keep_id = 0;
    trigger_catalog_reload();
    logmsg("search: '%s'", app.search);
}

void search_open_overlay(void) {
    if (!app.online) return;
    snprintf(app.search_edit, sizeof app.search_edit, "%s", app.search);
    app.kb_path = 0;
    app.search_open = 1;
    app.search_kr = 2;
    app.search_kc = 0;
    SDL_StartTextInput();
}

/* ================================================================== native PS5 IME
   The system's own on-screen keyboard (libSceImeDialog), in place of the
   in-app grid. Its imports fault until the title loads the module by id
   (SCE_SYSMODULE_IME_DIALOG, 0x0096), and the dialog family refuses to start
   until sceCommonDialogInitialize() has been called once. The parameter block
   is the 96-byte SceImeDialogParam (the PS4 layout, which the PS5 keeps); the
   text is UTF-16 because the console reads 16-bit units while this toolchain's
   wchar_t is 4 bytes. Any failure leaves the caller to open the in-app grid. */
typedef struct {
    int32_t userId;
    int32_t type;              /* 0 default, 1 basic latin, 2 url, 3 mail, 4 number */
    uint64_t supportedLanguages;
    int32_t enterLabel;        /* 0 default, 1 send, 2 search, 3 go */
    int32_t inputMethod;       /* 0 default */
    void* filter;
    uint32_t option;
    uint32_t maxTextLength;    /* characters */
    uint16_t* inputTextBuffer; /* UTF-16: starting text in, typed text out */
    float posx, posy;          /* 1920x1080 panel coordinates */
    int32_t halign, valign;    /* 0 start, 1 center, 2 end */
    const uint16_t* placeholder;
    const uint16_t* title;
    int8_t reserved[16];
} ime_param_t;

typedef struct {
    int32_t outcome;           /* 0 ok, 1 canceled by the user, 2 aborted */
    int8_t reserved[12];
} ime_result_t;

_Static_assert(sizeof(ime_param_t) == 96, "SceImeDialogParam is 96 bytes");
_Static_assert(offsetof(ime_param_t, inputTextBuffer) == 40 && offsetof(ime_param_t, title) == 72,
               "SceImeDialogParam layout");
_Static_assert(sizeof(ime_result_t) == 16, "SceImeDialogResult is 16 bytes");

int sceCommonDialogInitialize(void);
int sceSysmoduleLoadModule(unsigned short id);
int sceSysmoduleIsLoaded(unsigned short id);
int sceUserServiceGetForegroundUser(int32_t* userId);
int sceUserServiceGetInitialUser(int32_t* userId);
int sceImeDialogInit(const ime_param_t* param, void* extended);
int sceImeDialogGetStatus(void);
int sceImeDialogGetResult(ime_result_t* result);
int sceImeDialogTerm(void);

#define IME_SYSMODULE 0x0096
#define IME_MAX_CHARS 63        /* dialog limit (chars); search holds 255 UTF-8 bytes */
#define IME_TEXT_UNITS 2049     /* the dialog's own maximum (2048) + terminator */
#define IME_START_POLLS 120     /* ~2 s for the system to bring the dialog up */

static int g_ime_loaded; /* the IME sysmodule is loaded: its imports are callable */
static int g_ime_cd_ok;  /* sceCommonDialogInitialize() ran (0 or already-initialized) */
static uint16_t g_ime_text[IME_TEXT_UNITS];
static const uint16_t g_ime_title[] = u"Search games";
static const uint16_t g_ime_placeholder[] = u"Game name";
static const uint16_t g_ime_path_title[] = u"Custom PS5SX2 folder";
static const uint16_t g_ime_path_placeholder[] = u"/.../PCSX2";
static ime_param_t g_ime_param;

static void ime_utf8_to_utf16(const char* in, uint16_t* out, size_t cap) {
    size_t o = 0;
    const unsigned char* p = (const unsigned char*)(in ? in : "");
    while (*p && o + 2 < cap) {
        uint32_t cp = *p++;
        if (cp >= 0xC0 && cp < 0xE0 && (p[0] & 0xC0) == 0x80) {
            cp = ((cp & 0x1F) << 6) | (p[0] & 0x3F);
            p += 1;
        } else if (cp >= 0xE0 && cp < 0xF0 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80) {
            cp = ((cp & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if (cp >= 0xF0 && cp < 0xF8 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80 &&
                   (p[2] & 0xC0) == 0x80) {
            cp = ((cp & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else if (cp >= 0x80) {
            cp = '?';
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[o++] = (uint16_t)(0xD800 + (cp >> 10));
            out[o++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            out[o++] = (uint16_t)cp;
        }
    }
    out[o] = 0;
}

static void ime_utf16_to_utf8(const uint16_t* in, char* out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 5 < cap; i++) {
        uint32_t cp = in[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (in[++i] - 0xDC00);
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) {
            out[o++] = (char)cp;
        } else if (cp < 0x800) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = 0;
}

/* SDL's PS5 video driver polls the keyboard dialog from SDL_PollEvent and would
   call sceImeDialogInit from SDL_StartTextInput. Until the IME module is loaded
   libSceImeDialog's imports sit at address 0, so build.sh wraps those two calls
   (--wrap): SDL then sees "no dialog" / "refused" instead of jumping to 0. */
int __real_sceImeDialogInit(const ime_param_t* param, void* extended);
int __real_sceImeDialogGetStatus(void);
int __wrap_sceImeDialogInit(const ime_param_t* param, void* extended) {
    return g_ime_loaded ? __real_sceImeDialogInit(param, extended) : -1;
}
int __wrap_sceImeDialogGetStatus(void) {
    return g_ime_loaded ? __real_sceImeDialogGetStatus() : 0; /* SCE_IME_DIALOG_STATUS_NONE */
}

/* Loads the IME dialog module (startup: main.c, and a retry from ime_open), then
   brings the dialogs' common part up once. 0 = no native keyboard on this run. */
int ime_preload(void) {
    if (!g_ime_loaded) {
        int rc = sceSysmoduleLoadModule(IME_SYSMODULE);
        int loaded = rc == 0 || sceSysmoduleIsLoaded(IME_SYSMODULE) == 0;
        logmsg("ime: sceSysmoduleLoadModule(0x%04x) 0x%08x%s", IME_SYSMODULE, (unsigned)rc,
               loaded ? " loaded" : " FAILED");
        if (!loaded) return 0;
        g_ime_loaded = 1;
    }
    if (!g_ime_cd_ok) {
        int cd = sceCommonDialogInitialize(); /* 0x80B80002 = already initialized */
        logmsg("ime: sceCommonDialogInitialize 0x%08x", (unsigned)cd);
        if (cd != 0 && (unsigned)cd != 0x80B80002u) return 0;
        g_ime_cd_ok = 1;
    }
    return 1;
}

static int ime_user(void) {
    int32_t user = -1;
    if (sceUserServiceGetForegroundUser(&user) != 0 || user < 0) {
        user = -1;
        sceUserServiceGetInitialUser(&user);
    }
    return user >= 0 ? (int)user : -1;
}

static int ime_open(int for_path) {
    if (!ime_preload()) return 0;
    int user = ime_user();
    if (user < 0) {
        logmsg("ime: no signed-in user");
        return 0;
    }
    int stale = sceImeDialogGetStatus();
    if (stale != 0) {
        logmsg("ime: stale dialog (status %d), terminating it", stale);
        sceImeDialogTerm();
    }

    memset(g_ime_text, 0, sizeof g_ime_text);
    ime_utf8_to_utf16(for_path ? app.custom_edit : app.search, g_ime_text, IME_MAX_CHARS + 1);

    memset(&g_ime_param, 0, sizeof g_ime_param);
    g_ime_param.userId = user;
    g_ime_param.type = for_path ? 2 : 0; /* 2 = URL/path keyboard, 0 = system default */
    g_ime_param.enterLabel = for_path ? 3 : 2;
    g_ime_param.maxTextLength = IME_MAX_CHARS;
    g_ime_param.inputTextBuffer = g_ime_text;
    g_ime_param.posx = 960.0f; /* centred on the 1920x1080 panel */
    g_ime_param.posy = 540.0f;
    g_ime_param.halign = 1;
    g_ime_param.valign = 1;
    g_ime_param.placeholder = for_path ? g_ime_path_placeholder : g_ime_placeholder;
    g_ime_param.title = for_path ? g_ime_path_title : g_ime_title;

    int rc = sceImeDialogInit(&g_ime_param, NULL);
    logmsg("ime: sceImeDialogInit(%s) user=%d 0x%08x", for_path ? "path" : "search", user, (unsigned)rc);
    if (rc < 0) return 0;
    app.ime_open = 1;
    app.ime_polls = 0;
    app.ime_seen_running = 0;
    app.ime_for_path = for_path ? 1 : 0;
    return 1;
}

/* Trim + sanity-check the custom folder path typed by the user and send it to
   the service; the service validates it again and reports present/usable. */
static void custom_edit_apply(void) {
    char* s = app.custom_edit;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    if (s[0]) {
        if (s[0] != '/') {
            snprintf(app.notice, sizeof app.notice, "Path must start with /");
            app.notice_ms = SDL_GetTicks();
            logmsg("custom folder: rejected '%s' (not absolute)", s);
            return;
        }
        for (const char* p = s; *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == '"' || c == '\\') {
                snprintf(app.notice, sizeof app.notice, "Path has invalid characters");
                app.notice_ms = SDL_GetTicks();
                logmsg("custom folder: rejected path with invalid characters");
                return;
            }
        }
    }
    char clean[256];
    snprintf(clean, sizeof clean, "%s", s);
    snprintf(app.custom_edit, sizeof app.custom_edit, "%s", clean);
    logmsg("custom folder: requested '%s'", clean);
    request_set_custom_root(clean);
}

void search_open_dialog(void) {
    if (!app.online) {
        logmsg("search: offline - triangle ignored");
        return;
    }
    if (app.ime_open || app.search_open) return;
    snprintf(app.search_edit, sizeof app.search_edit, "%s", app.search);
    if (ime_open(0)) return; /* the native PS5 keyboard */
    logmsg("search: native keyboard unavailable, using the in-app one");
    search_open_overlay();
}

void path_open_dialog(void) {
    if (app.ime_open || app.search_open) return;
    if (!app.online) {
        logmsg("custom folder: offline - ignored");
        return;
    }
    snprintf(app.custom_edit, sizeof app.custom_edit, "%s", app.custom_root);
    if (ime_open(1)) return; /* the native PS5 keyboard */
    logmsg("custom folder: native keyboard unavailable, using the in-app one");
    snprintf(app.search_edit, sizeof app.search_edit, "%s", app.custom_edit);
    app.kb_path = 1;
    app.search_open = 1;
    app.search_kr = 2;
    app.search_kc = 0;
    SDL_StartTextInput();
}

void search_ime_poll(void) {
    if (!app.ime_open) return;
    int status = sceImeDialogGetStatus();
    app.ime_polls++;
    if (status == 1) { /* running */
        if (!app.ime_seen_running) logmsg("ime: dialog up");
        app.ime_seen_running = 1;
        return;
    }
    if (status == 0) { /* none */
        if (!app.ime_seen_running && app.ime_polls < IME_START_POLLS) return; /* still coming up */
        logmsg("ime: dialog %s", app.ime_seen_running ? "ended without a result" : "never came up");
        if (app.ime_seen_running) sceImeDialogTerm();
        app.ime_open = 0;
        app.ime_for_path = 0;
        return;
    }
    if (status != 2) { /* neither none/running/finished: an error code */
        logmsg("ime: status 0x%08x", (unsigned)status);
        sceImeDialogTerm();
        app.ime_open = 0;
        app.ime_for_path = 0;
        return;
    }
    /* finished */
    ime_result_t res;
    memset(&res, 0, sizeof res);
    int got = sceImeDialogGetResult(&res);
    int term = sceImeDialogTerm();
    int was_path = app.ime_for_path;
    app.ime_open = 0;
    app.ime_for_path = 0;
    logmsg("ime: finished result=0x%08x outcome=%d term=0x%08x", (unsigned)got, (int)res.outcome, (unsigned)term);
    if (got != 0 || res.outcome != 0) return; /* canceled / aborted: keep the old value */
    if (was_path) {
        ime_utf16_to_utf8(g_ime_text, app.custom_edit, sizeof app.custom_edit);
        custom_edit_apply();
    } else {
        ime_utf16_to_utf8(g_ime_text, app.search_edit, sizeof app.search_edit);
        search_apply();
    }
}

void pump_events(void) {
    /* While the native keyboard is up the system owns the input, and SDL's own
       PS5 event pump watches the same IME dialog: it would consume the finished
       result (send a Return key event itself and terminate the dialog) before
       search_ime_poll() could read the text. Leave SDL events alone until then. */
    if (app.ime_open) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) g_running = 0;
        if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad) g_pad = SDL_GameControllerOpen(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_pad) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
        if (e.type == SDL_TEXTINPUT && app.search_open) {
            search_append(e.text.text);
            continue;
        }
        if (e.type == SDL_KEYDOWN && !e.key.repeat) {
            if (app.search_open) {
                if (e.key.keysym.sym == SDLK_BACKSPACE) search_backspace();
                else if (e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_KP_ENTER) search_apply();
                else if (e.key.keysym.sym == SDLK_ESCAPE) search_close();
                else if (e.key.keysym.sym == SDLK_UP) g_hits[PB_UP] = 1;
                else if (e.key.keysym.sym == SDLK_DOWN) g_hits[PB_DOWN] = 1;
                else if (e.key.keysym.sym == SDLK_LEFT) g_hits[PB_LEFT] = 1;
                else if (e.key.keysym.sym == SDLK_RIGHT) g_hits[PB_RIGHT] = 1;
                continue;
            }
            switch (e.key.keysym.sym) {
                case SDLK_UP: g_hits[PB_UP] = 1; break;
                case SDLK_DOWN: g_hits[PB_DOWN] = 1; break;
                case SDLK_LEFT: g_hits[PB_LEFT] = 1; break;
                case SDLK_RIGHT: g_hits[PB_RIGHT] = 1; break;
                case SDLK_RETURN: g_hits[PB_A] = 1; break;
                case SDLK_BACKSPACE:
                case SDLK_ESCAPE: g_hits[PB_B] = 1; break;
                case SDLK_x: g_hits[PB_X] = 1; break;
                case SDLK_y: g_hits[PB_Y] = 1; break;
                case SDLK_q: g_hits[PB_L1] = 1; break;
                case SDLK_e: g_hits[PB_R1] = 1; break;
                case SDLK_TAB: g_hits[PB_START] = 1; break;
                case SDLK_f:
                case SDLK_SLASH: g_hits[PB_Y] = 1; break;
                case SDLK_r: g_hits[PB_R3] = 1; break;
            }
        }
    }
}

/* ---- global keys: R3 (or the keyboard's R) mutes / unmutes the soundtrack ---- */

void handle_global_input(void) {
    if (g_hits[PB_R3]) {
        app.music_muted = !app.music_muted;
        audio_set_muted(app.music_muted);
        app.music_note_ms = SDL_GetTicks() ? SDL_GetTicks() : 1u;
        core_save_conf_music();
        logmsg("music: %s", app.music_muted ? "muted" : "on");
    }
}

/* ---- screen actions ---- */

void open_detail_for_selected(void) {
    if (app.sel < 0 || app.sel >= app.n) return;
    cat_item_t* it = &app.items[app.sel];
    memset(&app.d, 0, sizeof app.d);
    app.d.id = it->id;
    app.d.state = it->state;
    snprintf(app.d.title, sizeof app.d.title, "%s", it->title);
    snprintf(app.d.tid, sizeof app.d.tid, "%s", it->tid);
    snprintf(app.d.region, sizeof app.d.region, "%s", it->region);
    snprintf(app.d.date, sizeof app.d.date, "%s", it->date);
    app.d.size = it->size;
    app.d.valid = 0; /* filled by GET /api/game; the stub shows title/size meanwhile */
    app.detail_id = it->id;
    app.notice[0] = 0;
    app.drive_pick = 0;
    app.screen = SCR_DETAIL;
    app.detail_need = it->id;
}

/* ---- top tabs (L1/R1) and genre categories (L2/R2) ----
   The top bar has three tabs: STORE, IN PS5SX2 and DOWNLOADS. The genre pills
   (All Games, Action, ...) are a separate row under it. In PS5SX2 is a tab,
   never a pill, so the genre cycle steps over its category index. */

static int cat_idx_is_ps5sx3(int i) {
    return i >= 0 && i < app.ncats && app.cats[i].id == 1;
}

static int tab_current(void) {
    if (app.screen == SCR_DOWNLOADS) return 2;
    if (cat_idx_is_ps5sx3(app.cat_sel)) return 1;
    return 0;
}

static void tab_switch(int tab) {
    if (tab < 0) tab = 0;
    if (tab > 2) tab = 2;
    if (tab_current() == 0 && !cat_idx_is_ps5sx3(app.cat_sel)) app.store_cat = app.cat_sel;
    if (tab == 2) {
        app.screen = SCR_DOWNLOADS;
        app.dl_last_poll = 0;
        app.inst_last_poll = 0;
        return;
    }
    app.screen = SCR_CATALOG;
    if (tab == 1) {
        for (int i = 0; i < app.ncats; i++) {
            if (app.cats[i].id == 1) {
                if (app.cat_sel != i) {
                    app.cat_sel = i;
                    app.reload_keep_id = 0;
                    trigger_catalog_reload();
                }
                return;
            }
        }
        return; /* no In PS5SX2 category from the service yet: stay on STORE */
    }
    if (cat_idx_is_ps5sx3(app.cat_sel)) {
        int back = app.store_cat;
        if (back < 0 || back >= app.ncats || cat_idx_is_ps5sx3(back)) back = 0;
        app.cat_sel = back;
        app.reload_keep_id = 0;
        trigger_catalog_reload();
    }
}

/* one step through the genre pills only, wrapping past All Games */
static int cat_step_genre(int from, int dir) {
    int n = app.ncats;
    if (n <= 0) return from;
    int i = from;
    for (int k = 0; k < n; k++) {
        i = (i + dir + n) % n;
        if (!cat_idx_is_ps5sx3(i)) return i;
    }
    return from;
}

/* L1/R1 cycles the top tabs; L2/R2 cycles the genre pills */
static int handle_tab_hits(void) {
    if (g_hits[PB_L1] || g_hits[PB_R1]) {
        tab_switch((tab_current() + (g_hits[PB_R1] ? 1 : 2)) % 3);
        return 1;
    }
    return 0;
}

void handle_catalog_input(void) {
    /* offline: Cross retries the service launch (the starting screen's X hint) */
    if (!app.online) {
        if (g_hits[PB_A]) request_start_service();
        return;
    }
    /* remove confirmation overlay (opened from the In PS5SX2 category) */
    if (app.inst_confirm == 2) return; /* removal request in flight */
    if (app.inst_confirm == 1) {
        if (g_hits[PB_A]) {
            app.inst_confirm = 2;
            request_remove_installed(app.rm_id);
            return;
        }
        if (g_hits[PB_B] || g_hits[PB_START]) { app.inst_confirm = 0; return; }
        return;
    }
    if (g_hits[PB_B]) {
        /* Circle backs out one level: clear the search first, then leave a
           category for All Games. */
        if (app.search[0]) {
            app.search[0] = 0;
            trigger_catalog_reload();
        } else if (app.cat_sel > 0) {
            app.cat_sel = 0;
            app.store_cat = 0;
            app.reload_keep_id = 0;
            trigger_catalog_reload();
        }
        return;
    }
    {
        int in_ps5sx3 = app.cat_sel >= 0 && app.cat_sel < app.ncats && app.cats[app.cat_sel].id == 1;
        if (in_ps5sx3 && g_hits[PB_X]) {
            /* Square in the In PS5SX2 category: remove the selected game */
            if (app.n > 0 && app.sel >= 0 && app.sel < app.n && app.items[app.sel].state > 0) {
                cat_item_t* it = &app.items[app.sel];
                app.rm_id = it->id;
                snprintf(app.rm_title, sizeof app.rm_title, "%s", it->title);
                snprintf(app.rm_tid, sizeof app.rm_tid, "%s", it->tid);
                app.inst_confirm = 1;
            }
            return;
        }
    }
    if (g_hits[PB_START] || g_hits[PB_X]) { /* Options / Square: downloads */
        app.screen = SCR_DOWNLOADS;
        app.dl_last_poll = 0;
        app.inst_last_poll = 0;
        return;
    }
    if (g_hits[PB_Y]) { search_open_dialog(); return; }
    if (handle_tab_hits()) return;
    if (g_hits[PB_L2] || g_hits[PB_R2]) {
        if (app.ncats > 0) {
            int next = cat_step_genre(app.cat_sel, g_hits[PB_R2] ? 1 : -1);
            if (next != app.cat_sel) {
                app.cat_sel = next;
                app.store_cat = next;
                app.reload_keep_id = 0;
                trigger_catalog_reload();
            }
        }
        return;
    }
    if (app.n == 0) return;
    if (g_hits[PB_LEFT] && app.sel % COLS != 0) app.sel--;
    if (g_hits[PB_RIGHT] && app.sel % COLS != COLS - 1 && app.sel + 1 < app.n) app.sel++;
    if (g_hits[PB_UP] && app.sel >= COLS) app.sel -= COLS;
    if (g_hits[PB_DOWN]) {
        int want = app.sel + COLS;
        if (want < app.n) app.sel = want;
        else if (app.n < app.total && !app.cat_done) {
            /* next row is the next catalogue page: jump to the last loaded card of
               this column when the page lands (the prefetch is kicked from main) */
            app.sel = app.n - 1;
        }
    }
    if (app.sel < 0) app.sel = 0;
    if (app.sel >= app.n) app.sel = app.n - 1;
    int row = app.sel / COLS;
    if (row < app.top_row) app.top_row = row;
    if (row >= app.top_row + VIS_ROWS) app.top_row = row - VIS_ROWS + 1;
    if (app.top_row < 0) app.top_row = 0;
    if (g_hits[PB_A]) open_detail_for_selected();
}

void handle_detail_input(void) {
    if (handle_tab_hits()) return;
    if (g_hits[PB_B]) {
        app.screen = SCR_CATALOG;
        app.detail_pending = 0;
        return;
    }
    if (g_hits[PB_X]) {
        int mine = (app.job_id > 0 && app.job_uid == app.d.uid && app.job_state[0] && !job_terminal(app.job_state));
        if (mine) {
            request_ctl(J_CANCEL, app.job_id);
            return;
        }
        app.screen = SCR_DOWNLOADS;
        app.dl_last_poll = 0;
        app.inst_last_poll = 0;
        return;
    }
    if (!app.d.valid) return;
    if (app.d.nvar > 1 && (g_hits[PB_LEFT] || g_hits[PB_RIGHT])) {
        int dir = g_hits[PB_RIGHT] ? 1 : -1;
        app.d.vsel = (app.d.vsel + dir + app.d.nvar) % app.d.nvar;
        detail_sync_selected();
        app.notice[0] = 0;
        app.notice_ms = SDL_GetTicks();
        logmsg("detail: version %d/%d selected (%s %s)", app.d.vsel + 1, app.d.nvar, app.d.region, app.d.tid);
        return;
    }
    int mine = (app.job_id > 0 && app.job_uid == app.d.uid && app.job_state[0] && !job_terminal(app.job_state));
    if (g_hits[PB_A]) {
        if (mine) send_start_download(); /* toggles pause/resume while active */
        else if (app.d.state != 2 || app.d.dlc_missing > 0) send_start_download();
    }
}

/* Download destination picker (detail screen): Left/Right picks internal data
   partition (0), external /mnt/ext0 (1), external /mnt/ext1 (2) or the custom
   folder (3). Cross confirms, Square edits the custom folder path, Circle goes back. */
void handle_drive_picker_input(void) {
    if (g_hits[PB_B] || g_hits[PB_START]) {
        app.drive_pick = 0;
        return;
    }
    if (g_hits[PB_LEFT] || g_hits[PB_UP]) app.drive_sel = (app.drive_sel + 3) % 4;
    if (g_hits[PB_RIGHT] || g_hits[PB_DOWN]) app.drive_sel = (app.drive_sel + 1) % 4;
    if (app.drive_sel < 0 || app.drive_sel > 3) app.drive_sel = 0;
    if (g_hits[PB_X]) { /* Square: type / change the custom folder */
        if (app.drive_sel == 3) path_open_dialog();
        return;
    }
    if (g_hits[PB_A]) {
        if (app.drive_sel == 1 && !app.ext_drive0_ok) {
            snprintf(app.notice, sizeof app.notice, "External drive not detected at /mnt/ext0");
            app.notice_ms = SDL_GetTicks();
            logmsg("drive picker: /mnt/ext0 not detected, staying open");
            return;
        }
        if (app.drive_sel == 2 && !app.ext_drive1_ok) {
            snprintf(app.notice, sizeof app.notice, "External drive not detected at /mnt/ext1");
            app.notice_ms = SDL_GetTicks();
            logmsg("drive picker: /mnt/ext1 not detected, staying open");
            return;
        }
        if (app.drive_sel == 3) {
            if (!app.custom_root[0]) {
                logmsg("drive picker: no custom folder set - opening path editor");
                path_open_dialog();
                return;
            }
            if (!app.custom_ok) {
                snprintf(app.notice, sizeof app.notice, "Custom folder not reachable - press Square to change it");
                app.notice_ms = SDL_GetTicks();
                logmsg("drive picker: custom folder %s not reachable, staying open", app.custom_root);
                return;
            }
        }
        app.drive_pick = 0;
        const char* dst;
        if (app.drive_sel == 3) dst = app.custom_root;
        else if (app.drive_sel == 2) dst = "external /mnt/ext1";
        else if (app.drive_sel == 1) dst = "external /mnt/ext0";
        else dst = "internal";
        logmsg("drive picker: %s confirmed for %s", dst, app.d.title);
        start_download_on_drive(app.drive_sel);
    }
}

/* Self-update prompt: Cross confirms the install, Circle skips it for this
   version, D-pad Up/Down scrolls the release notes. */
void handle_update_prompt_input(void) {
    if (app.upd_prompt_mode == 1) {
        if (!strcmp(app.upd_state, "error")) {
            /* the install attempt failed before the app could react in J_STATUS */
            if (g_hits[PB_A]) {
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
                snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                         app.upd_msg[0] ? app.upd_msg : "Update failed");
            } else if (g_hits[PB_B] || g_hits[PB_START]) {
                app.upd_prompt_open = 0;
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
            }
            return;
        }
        if (g_hits[PB_B] || g_hits[PB_START]) {
            app.upd_prompt_open = 0;
            logmsg("update: install overlay hidden (install continues)");
        }
        return;
    }
    int maxs = app.upd_nlines - UPD_VIS_LINES;
    if (maxs < 0) maxs = 0;
    if (g_hits[PB_DOWN] && app.upd_notes_scroll < maxs) app.upd_notes_scroll++;
    if (g_hits[PB_UP] && app.upd_notes_scroll > 0) app.upd_notes_scroll--;
    if (g_hits[PB_R2]) {
        app.upd_notes_scroll += UPD_VIS_LINES;
        if (app.upd_notes_scroll > maxs) app.upd_notes_scroll = maxs;
    }
    if (g_hits[PB_L2]) {
        app.upd_notes_scroll -= UPD_VIS_LINES;
        if (app.upd_notes_scroll < 0) app.upd_notes_scroll = 0;
    }
    if (g_hits[PB_B] || g_hits[PB_START]) {
        snprintf(app.upd_dismissed_version, sizeof app.upd_dismissed_version, "%s",
                 app.upd_prompt_version[0] ? app.upd_prompt_version : app.upd_version);
        app.upd_prompt_open = 0;
        logmsg("update: prompt dismissed for %s", app.upd_dismissed_version);
        return;
    }
    if (g_hits[PB_A]) {
        if (!app.online) {
            logmsg("update: install ignored, service offline");
            return;
        }
        app.upd_action_err[0] = 0;
        app.upd_install_seen_active = 0;
        if (!strcmp(app.upd_state, "ready")) {
            app.upd_consent = 1;
            app.upd_prompt_mode = 1;
            logmsg("update: user confirmed install of staged %s", app.upd_prompt_version);
        } else {
            app.upd_consent = 1;
            app.upd_install_sent = 0;
            app.upd_prompt_mode = 1;
            logmsg("update: user confirmed download+install of %s", app.upd_prompt_version);
        }
    }
}

static int dl_selected_index(void) {
    for (int i = 0; i < app.ndl; i++)
        if (app.dl[i].id == app.dl_sel_id) return i;
    return -1;
}

void handle_downloads_input(void) {
    if (handle_tab_hits()) return;
    if (g_hits[PB_B] || g_hits[PB_START]) { app.screen = SCR_CATALOG; return; }
    if (app.ndl <= 0) return;
    int idx = dl_selected_index();
    if (idx < 0) { idx = 0; app.dl_sel_id = app.dl[0].id; }
    int want = idx;
    if (g_hits[PB_UP]) want = idx > 0 ? idx - 1 : idx;
    if (g_hits[PB_DOWN]) want = idx + 1 < app.ndl ? idx + 1 : idx;
    if (want != idx) { app.dl_sel_id = app.dl[want].id; idx = want; }
    dl_item_t* it = &app.dl[idx];
    if (g_hits[PB_A]) {
        if (!strcmp(it->state, "paused")) request_ctl(J_RESUME, it->id);
        else if (!job_terminal(it->state)) request_ctl(J_PAUSE, it->id);
    }
    if (g_hits[PB_X]) {
        if (!job_terminal(it->state)) request_ctl(J_CANCEL, it->id);
    }
}

void handle_search_input(void) {
    if (g_hits[PB_B]) { search_close(); return; }
    if (g_hits[PB_UP] && app.search_kr > 0) app.search_kr--;
    if (g_hits[PB_DOWN] && app.search_kr < 4) app.search_kr++;
    if (g_hits[PB_LEFT] && app.search_kc > 0) app.search_kc--;
    if (g_hits[PB_RIGHT]) {
        if (app.search_kr < 4) {
            if (app.search_kc < 9) app.search_kc++;
        } else if (app.search_kc < 2) app.search_kc++;
    }
    if (g_hits[PB_Y] && app.search_kr < 4) { search_append(" "); return; }
    if (g_hits[PB_X] && !(app.search_kr == 4 && app.search_kc == 1)) { search_backspace(); return; }
    if (g_hits[PB_L1]) app.search_kr = app.search_kr > 0 ? app.search_kr - 1 : 0;
    if (g_hits[PB_R1]) app.search_kr = app.search_kr < 4 ? app.search_kr + 1 : 4;
    if (g_hits[PB_A]) {
        if (app.search_kr < 4) {
            const char* key = app.kb_path ? KB_PATH_ROWS[app.search_kr][app.search_kc]
                                          : KB_ROWS[app.search_kr][app.search_kc];
            search_append(key);
        } else if (app.search_kc == 0) {
            search_append(" ");
        } else if (app.search_kc == 1) {
            app.search_edit[0] = 0;
        } else {
            search_apply();
        }
    }
}
