// ActionSTORE PS2 - drawing: top bar, horizontal category tabs, poster wall,
// detail, downloads (queue + removable PS5SX2 games), search, offline screen.
#define _GNU_SOURCE
#include "app.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>

/* catalogue layout: full-width poster wall under the horizontal menus.
   8 columns x 3 rows = 24 games per screen (v0.3.0; was 6 x 2 = 12). */
#define GRID_GAP_X 16
#define GRID_COVER_H 212
#define GRID_ROW_GAP 12
#define GRID_Y0 288

/* downloads screen list */
#define DL_ROW_H 84
#define DL_ROW_GAP 10
#define DL_Y0 240
#define DL_MAX_ROWS 7

/* ------------------------------------------------------------------ basics */

/* Cached background: the gradient + orbs + ambient cover are composed once per
   selection in ui.c and drawn with a single texture copy (the old per-frame
   gradient/orb/cover blending was the main reason the UI felt slow). */
static void draw_background(void) { ui_bg_draw(); }

static void draw_screen_bg(int key, int media, int alpha, uint32_t veil_top, uint32_t veil_bottom) {
    cover_entry_t* ce = media > 0 ? cover_find(media) : NULL;
    if (ce && ce->thumb) ui_bg_set_ambient(key, ce->thumb, alpha, veil_top, veil_bottom);
    else ui_bg_clear_ambient();
    ui_bg_draw();
}

/* Compact region chip text for the narrow 8-column cards: "US · EU · JP" ->
   "US+2" (first region word + count of the others). */
static void region_chip_text(const char* r, char* out, size_t cap) {
    if (!r || !r[0]) { snprintf(out, cap, "PS2"); return; }
    const char* sep = strstr(r, " · ");
    if (!sep) {
        size_t n = 0;
        while (r[n] && r[n] != ' ' && n + 1 < cap && n < 16) { out[n] = r[n]; n++; }
        out[n] = 0;
        return;
    }
    int more = 1;
    const char* p = sep;
    while ((p = strstr(p, " · ")) != NULL) { more++; p += 3; }
    char first[16];
    size_t n = (size_t)(sep - r);
    for (size_t i = 0; i < n && i < sizeof first - 1; i++) first[i] = r[i];
    if (n > sizeof first - 1) n = sizeof first - 1;
    first[n] = 0;
    for (size_t i = 0; first[i]; i++)
        if (first[i] == ' ') { first[i] = 0; break; }
    snprintf(out, cap, "%s+%d", first, more);
}

static void draw_cover_placeholder(int x, int y, int w, int h, const char* title) {
    ui_round_rect_grad(x, y, w, h, 14, 0xFF25252Au, 0xFF141416u);
    ui_round_rect_outline(x, y, w, h, 14, 1, 0x22FFFFFFu);
    /* slow moving sheen while the real cover is still loading */
    {
        double ph = fmod(now_sec() * 0.35 + (double)((x * 7 + y * 13) % 97) / 97.0, 1.0);
        int sw = 54;
        int sx = x - sw + (int)((double)(w + sw) * ph);
        int x0 = sx < x + 6 ? x + 6 : sx;
        int x1 = sx + sw > x + w - 6 ? x + w - 6 : sx + sw;
        if (x1 > x0 + 2 && h > 24) ui_rect(x0, y + 10, x1 - x0, h - 20, 0x09FFFFFFu);
    }
    if (title && title[0]) {
        char initial[8];
        initial[0] = title[0];
        initial[1] = 0;
        unsigned char c0 = (unsigned char)initial[0];
        if (c0 >= 'a' && c0 <= 'z') initial[0] = (char)(c0 - 32);
        int tw = ui_text_w(F_LIGHT, initial);
        int th = ui_text_h(F_LIGHT);
        ui_text(F_LIGHT, x + (w - tw) / 2, y + (h - th) / 2 - 4, initial, 0x30FFFFFFu);
    }
}

static void draw_progress_pill(int x, int y, int w, int h, double frac, uint32_t col) {
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    ui_round_rect(x, y, w, h, h / 2, 0x26FFFFFF);
    int fw = (int)(w * frac);
    if (fw > h) ui_round_rect(x, y, fw, h, h / 2, col);
    else if (fw > 0) ui_round_rect(x, y, fw + 2, h, h / 2, col);
}

static void draw_progress_indeterminate(int x, int y, int w, int h, uint32_t col) {
    ui_round_rect(x, y, w, h, h / 2, 0x1FFFFFFF);
    double t = fmod(now_sec(), 1.4) / 1.4;
    int bw = w / 4;
    int bx = x + (int)((w + bw) * t) - bw;
    int x0 = bx < x ? x : bx;
    int x1 = bx + bw > x + w ? x + w : bx + bw;
    if (x1 - x0 > h) ui_round_rect(x0, y, x1 - x0, h, h / 2, col);
}

typedef struct { const char* key; const char* label; } hint_t;

static void draw_hints(const hint_t* h, int n) {
    ui_gradient_v(0, 960, 1920, 64, 0x00000000u, 0xF2050506u);
    ui_rect(0, 1024, 1920, 56, 0xF5050506u);
    if (!h || n <= 0) return;
    int x = CX;
    int y = 1024;
    for (int i = 0; i < n && x < CR - 100; i++) {
        int kw = ui_text_w(F_TINY, h[i].key) + 20;
        ui_round_rect(x, y, kw, 28, 9, C_PANEL);
        ui_round_rect_outline(x, y, kw, 28, 9, 1, 0x66FF7A1Au);
        ui_text(F_TINY, x + 10, y + (28 - ui_text_h(F_TINY)) / 2 - 1, h[i].key, C_ACCENT2);
        int lw = ui_text_w(F_SMALL, h[i].label);
        ui_text(F_SMALL, x + kw + 8, y + (28 - ui_text_h(F_SMALL)) / 2 - 1, h[i].label, C_TEXT2);
        x += kw + 8 + lw + 24;
    }
}

static void draw_brand_mark(int x, int y, int s) {
    if (g_brand_tex) {
        ui_img_draw(g_brand_tex, x, y, s, s);
        return;
    }
    ui_round_rect_grad(x, y, s, s, 12, 0xFFFF8A2Au, C_ACCENT);
    ui_round_rect_outline(x, y, s, s, 12, 1, 0x50FFFFFFu);
    ui_text_center(F_TITLE, x + s / 2, y + (s - ui_text_h(F_TITLE)) / 2 - 1, "AM", C_DARK);
}

/* ------------------------------------------------------------------ top bar (horizontal) */

static int cat_is_in_ps5sx3(void);

/* speaker glyph + MUSIC ON / MUSIC OFF pill at the far right of the top bar.
   R3 (keyboard R) toggles the soundtrack; the pill flashes green/amber when it
   changes. */
static void draw_speaker_glyph(int x, int cy, uint32_t col, int muted) {
    ui_round_rect(x, cy - 4, 6, 8, 2, col);
    for (int i = 0; i < 6; i++) {
        int h = 8 + i * 3;
        ui_round_rect(x + 6 + i * 2, cy - h / 2, 2, h, 1, col);
    }
    if (muted) ui_line((float)(x + 16), (float)(cy - 6), (float)(x + 26), (float)(cy + 6), 2.4f, C_RED);
    else ui_circle((float)(x + 25), (float)cy, 3.2f, col);
}

static void draw_mute_button(int x, int y, int w, int h) {
    int muted = audio_muted();
    unsigned int age = app.music_note_ms ? (unsigned int)(SDL_GetTicks() - app.music_note_ms) : 99999u;
    int flash = age < 1800u;
    ui_round_rect(x, y, w, h, h / 2, muted ? 0x12FFFFFFu : C_FIELD);
    ui_round_rect_outline(x, y, w, h, h / 2, flash ? 2 : 1,
                          flash ? (muted ? C_AMBER : C_GREEN) : (muted ? 0x33FFFFFFu : 0x44FF7A1Au));
    int cy = y + h / 2;
    draw_speaker_glyph(x + 16, cy, muted ? C_MUTED : C_ACCENT2, muted);
    const char* lbl = muted ? "MUSIC OFF" : "MUSIC ON";
    ui_text(F_TINY, x + 54, y + (h - ui_text_h(F_TINY)) / 2 - 1, lbl, muted ? C_TEXT3 : C_TEXT2);
}

static int draw_nav_tab(int x, int y, int h, const char* label, int active, int badge) {
    char b[16] = "";
    int bw = 0;
    if (badge > 0) {
        snprintf(b, sizeof b, "%d", badge);
        bw = ui_text_w(F_TINY, b) + 18;
    }
    int tw = ui_text_w(F_MED, label);
    int w = 26 + tw + (bw ? 12 + bw : 0) + 26;
    if (active) {
        ui_round_rect_outline(x - 4, y - 4, w + 8, h + 8, (h + 8) / 2, 2, 0x38FF7A1Au);
        ui_round_rect_grad(x, y, w, h, h / 2, 0xFFFF8A2Au, C_ACCENT);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x50FFFFFFu);
    } else {
        ui_round_rect(x, y, w, h, h / 2, C_FIELD);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x22FFFFFFu);
    }
    ui_text(F_MED, x + 26, y + (h - ui_text_h(F_MED)) / 2 - 1, label, active ? C_DARK : C_TEXT2);
    if (bw) {
        int px = x + 26 + tw + 12, py = y + (h - 24) / 2;
        ui_round_rect(px, py, bw, 24, 12, active ? C_DARK : 0x26FFFFFFu);
        ui_text_center(F_TINY, px + bw / 2, py + (24 - ui_text_h(F_TINY)) / 2 - 1, b,
                       active ? C_ACCENT2 : C_TEXT);
    }
    return w;
}

static void draw_topbar(void) {
    ui_gradient_v(0, 0, 1920, TOPBAR_H, 0xFF111114u, 0xFF0A0A0Cu);
    ui_gradient_h(0, 0, 560, 2, 0xD9FF7A1Au, 0x00FF7A1Au);

    /* brand */
    draw_brand_mark(CX, 25, 46);
    ui_text(F_MED, CX + 58, 23, "ACTION MAN", C_TEXT);
    char tag[64];
    snprintf(tag, sizeof tag, "STORE PS2  ·  v%s", APP_VERSION);
    ui_text(F_TINY, CX + 60, 54, tag, C_ACCENT2);

    /* STORE / IN PS5SX2 / DOWNLOADS tabs, horizontal next to the brand */
    int tx = CX + 330;
    int in_cat_screen = (app.screen == SCR_CATALOG || app.screen == SCR_DETAIL);
    int in_ps5sx3 = cat_is_in_ps5sx3();
    int store_active = in_cat_screen && !in_ps5sx3;
    int ps5sx3_active = in_cat_screen && in_ps5sx3;
    int ps5sx3_badge = 0;
    for (int i = 0; i < app.ncats; i++)
        if (app.cats[i].id == 1) { ps5sx3_badge = app.cats[i].count; break; }
    int dl_badge = app.ndl_active > 0 ? app.ndl_active : (job_active_now() ? 1 : 0);
    tx += draw_nav_tab(tx, 27, 46, "STORE", store_active, 0);
    tx += 12;
    tx += draw_nav_tab(tx, 27, 46, "IN PS5SX2", ps5sx3_active, ps5sx3_badge);
    tx += 12;
    draw_nav_tab(tx, 27, 46, "DOWNLOADS", app.screen == SCR_DOWNLOADS, dl_badge);

    /* status cluster, right aligned */
    char l1[128], l2[256];
    uint32_t dot = C_GREEN;
    if (app.online) {
        char num[32];
        fmt_int_commas(app.catalog_count, num, sizeof num);
        snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
        if (job_active_now() && !strcmp(app.job_state, "downloading") && app.job_total > 0) {
            int pct = (int)(100.0 * app.job_got / app.job_total);
            snprintf(l2, sizeof l2, "downloading  ·  %d%%", pct);
            dot = C_ACCENT2;
        } else if (job_active_now() && !strcmp(app.job_state, "paused")) {
            snprintf(l2, sizeof l2, "download paused  ·  open Downloads to resume");
            dot = C_AMBER;
        } else if (job_active_now()) {
            snprintf(l2, sizeof l2, "starting download%s", app.job_state[0] ? "…" : "");
            dot = C_ACCENT2;
        } else {
            snprintf(l2, sizeof l2, "PS5SX2 %s  ·  %d in library  ·  v%s",
                     app.emu_present ? "ready" : "not found", app.ingames_count, APP_VERSION);
        }
    } else {
        dot = C_AMBER;
        snprintf(l1, sizeof l1, "STARTING SERVICE…");
        snprintf(l2, sizeof l2, "ps2d  ·  port 34283");
    }
    {
        char usuf[96] = "";
        if (!strcmp(app.upd_state, "ready") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  update %s ready", app.upd_version);
        else if (!strcmp(app.upd_state, "downloading") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  downloading update %s", app.upd_version);
        else if (!strcmp(app.upd_state, "extracting") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  unpacking update %s", app.upd_version);
        else if (!strcmp(app.upd_state, "available") && app.upd_version[0])
            snprintf(usuf, sizeof usuf, "  ·  update %s available", app.upd_version);
        else if (!strcmp(app.upd_state, "checking"))
            snprintf(usuf, sizeof usuf, "  ·  checking for updates");
        if (usuf[0]) strncat(l2, usuf, sizeof l2 - strlen(l2) - 1);
    }
    /* soundtrack mute button, far right; the status cluster sits to its left */
    int mb_w = 150, mb_h = 42, mb_x = CR - mb_w, mb_y = 28;
    draw_mute_button(mb_x, mb_y, mb_w, mb_h);
    int sright = mb_x - 22;
    int w1 = ui_text_w(F_SM, l1);
    ui_text_right(F_SM, sright, 21, l1, C_TEXT2);
    ui_circle((float)(sright - w1 - 16), 21.0f + (float)ui_text_h(F_SM) * 0.5f + 1.0f, 5.0f, dot);
    ui_text_right(F_SMALL, sright, 54, l2, C_TEXT3);
    ui_rect(0, TOPBAR_H - 1, 1920, 1, C_LINE);
}

/* ------------------------------------------------------------------ offline screen */

void draw_service_starting(void) {
    double t = now_sec();
    float cx = 960.0f, cy = 330.0f, r = 38.0f;
    ui_ring(cx, cy, r, 4.0f, 0x24FFFFFFu);
    for (int i = 0; i < 10; i++) {
        double a = t * 4.2 + (double)i * 0.45;
        float px = cx + (float)cos(a) * r;
        float py = cy + (float)sin(a) * r;
        int alpha = 35 + (225 * i) / 9;
        uint32_t col = ((uint32_t)alpha << 24) | 0xFF7A1Au;
        ui_circle(px, py, 3.6f, col);
    }
    ui_text_center(F_H1, 960, 408, "Starting the store service", C_TEXT);
    if (app.svc_err[0]) {
        ui_text_center(F_SM, 960, 482, app.svc_err, C_AMBER);
        const char* hint;
        if (strstr(app.svc_err, "ELF loader"))
            hint = "Needs an ELF loader on port 9021: add the bundled elfldr to your autoloader (13.60 and below) or re-run ElNino (14.00+) - see INSTALL.txt.";
        else if (strstr(app.svc_err, "missing"))
            hint = "Reinstall the PPSA99421 folder - ps2d.elf must sit next to eboot.bin (see INSTALL.txt).";
        else
            hint = "The loader took ps2d.elf but the service did not start. On firmware 14.x use v0.3.14 or newer - see INSTALL.txt.";
        ui_text_center(F_SMALL, 960, 518, hint, C_TEXT3);
    } else {
        ui_text_center(F_SM, 960, 482, "The console-side service is launched automatically on this console.", C_TEXT2);
    }
    if (app.svc_msg[0] && !app.svc_err[0]) ui_text_center(F_SMALL, 960, 528, app.svc_msg, C_GREEN);
    {
        char lb[420];
        snprintf(lb, sizeof lb, "app log: %s  ·  service log: /data/ps2store/service.log", log_path());
        ui_text_center(F_SMALL, 960, 640, lb, C_MUTED);
    }
    hint_t hints[] = {{"X", "Retry"}};
    draw_hints(hints, 1);
}

/* ------------------------------------------------------------------ catalog screen */

/* compact category pill: smaller padding/font so all 15 categories fit in
   two wrapped rows without paging */
static int cat_pill_w(const char* name, int count) {
    char cnt[24];
    snprintf(cnt, sizeof cnt, "%d", count);
    return 14 + ui_text_w(F_SMALL, name) + 8 + ui_text_w(F_TINY, cnt) + 12 + 14;
}

static int draw_cat_pill(int x, int y, int h, const char* name, int count, int active) {
    char cnt[24];
    snprintf(cnt, sizeof cnt, "%d", count);
    int tw = ui_text_w(F_SMALL, name);
    int cw = ui_text_w(F_TINY, cnt) + 12;
    int w = 14 + tw + 8 + cw + 14;
    if (active) {
        ui_round_rect_outline(x - 3, y - 3, w + 6, h + 6, (h + 6) / 2, 2, 0x38FF7A1Au);
        ui_round_rect_grad(x, y, w, h, h / 2, 0xFFFF8A2Au, C_ACCENT);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x50FFFFFFu);
    } else {
        ui_round_rect(x, y, w, h, h / 2, C_PANEL);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, C_LINE);
    }
    ui_text(F_SMALL, x + 14, y + (h - ui_text_h(F_SMALL)) / 2 - 1, name, active ? C_DARK : C_TEXT2);
    int px = x + 14 + tw + 8, py = y + (h - 22) / 2;
    ui_round_rect(px, py, cw, 22, 11, active ? C_DARK : 0x1FFFFFFFu);
    ui_text_center(F_TINY, px + cw / 2, py + (22 - ui_text_h(F_TINY)) / 2 - 1, cnt,
                   active ? C_ACCENT2 : C_TEXT3);
    return w;
}

static void draw_skeleton_catalog(void) {
    const int mx = CX, mw = CW;
    const int gap_x = GRID_GAP_X;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = GRID_COVER_H;
    double t = fmod(now_sec(), 1.2) / 1.2;
    double pulse = sin(t * 3.14159265);
    uint32_t a_top = (uint32_t)(0x12 + (int)(0x0A * pulse)) << 24 | 0xFF9A55u;
    uint32_t a_bot = (uint32_t)(0x08 + (int)(0x05 * pulse)) << 24 | 0xFF9A55u;
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int x = mx + c * (card_w + gap_x);
            int y = GRID_Y0 + r * (cover_h + GRID_ROW_GAP);
            ui_round_rect_grad(x, y, card_w, cover_h, 14, a_top, a_bot);
            ui_round_rect(x + 12, y + cover_h - 46, card_w * 3 / 4, 14, 7, a_bot);
            ui_round_rect(x + 12, y + cover_h - 24, card_w / 2, 11, 5, a_bot);
        }
    }
}

static void draw_remove_confirm(void);

/* the fixed "In PS5SX2" category (id 1): games there can be removed outright */
static int cat_is_in_ps5sx3(void) {
    return app.cat_sel >= 0 && app.cat_sel < app.ncats && app.cats[app.cat_sel].id == 1;
}

void draw_catalog(void) {
    if (app.online && app.n > 0 && app.sel >= 0 && app.sel < app.n)
        draw_screen_bg(app.items[app.sel].media, app.items[app.sel].media, 0x40, 0xA8050506u, 0xE8050506u);
    else
        draw_background();
    draw_topbar();
    if (!app.online) { draw_service_starting(); return; }

    const int mx = CX, mw = CW;

    hint_t hints[8];
    int nh = 0;

    /* genre pills: wrapped across the full width in two rows so every genre is
       on screen at once; L2/R2 steps through them, L1/R1 switches the top tabs */
    {
        const int gap = 8, rowgap = 6, rowh = 38;
        int n = app.ncats > 24 ? 24 : app.ncats;
        int ws[24];
        for (int i = 0; i < n; i++)
            ws[i] = app.cats[i].id == 1 ? 0 : cat_pill_w(app.cats[i].name, app.cats[i].count);
        int cx = mx, cy = 106, rows_used = 0;
        for (int i = 0; i < n; i++) {
            if (app.cats[i].id == 1) continue; /* In PS5SX2 lives in the top bar now */
            int w2 = ws[i];
            if (cx > mx && cx + w2 > CR) {
                cx = mx;
                cy += rowh + rowgap;
                if (++rows_used >= 2) break; /* safety: never spill into the grid */
            }
            draw_cat_pill(cx, cy, rowh, app.cats[i].name, app.cats[i].count, i == app.cat_sel);
            cx += w2 + gap;
        }
    }

    /* search pill (triangle), right of the heading row */
    {
        int qw = 340, qx = CR - qw, qy = 194, qh = 44;
        ui_round_rect(qx, qy, qw, qh, 14, C_PANEL);
        ui_round_rect_outline(qx, qy, qw, qh, 14, 1, C_LINE);
        ui_ring((float)(qx + 28), (float)(qy + qh / 2 - 1), 7.0f, 2.0f, C_ACCENT2);
        ui_line((float)(qx + 33), (float)(qy + qh / 2 + 4), (float)(qx + 39), (float)(qy + qh / 2 + 10), 2.0f,
                C_ACCENT2);
        if (app.search[0])
            ui_text_clip(F_MED, qx + 54, qy + (qh - ui_text_h(F_MED)) / 2 - 1, qw - 72, app.search, C_TEXT);
        else
            ui_text(F_SM, qx + 54, qy + (qh - ui_text_h(F_SM)) / 2 - 1, "Search games  ·  △", C_TEXT3);
    }

    /* heading + subtitle */
    const char* cat_name = app.cat_sel < app.ncats ? app.cats[app.cat_sel].name : "All Games";
    char heading[160];
    if (app.search[0]) snprintf(heading, sizeof heading, "Search: %s", app.search);
    else snprintf(heading, sizeof heading, "%s", cat_name);
    ui_text_clip(F_H1, mx, 194, 1120, heading, C_TEXT);

    char num[32], sub[240];
    fmt_int_commas(app.total, num, sizeof num);
    if (app.search[0]) snprintf(sub, sizeof sub, "%s result%s for \"%s\"", num, app.total == 1 ? "" : "s", app.search);
    else if (app.n > 0 && app.n < app.total) {
        char loaded[32];
        fmt_int_commas(app.n, loaded, sizeof loaded);
        snprintf(sub, sizeof sub, "%s games  ·  %s loaded so far", num, loaded);
    } else snprintf(sub, sizeof sub, "%s titles  ·  PS2 only  ·  all regional versions inside", num);
    ui_text(F_TINY, mx + 2, 262, "ACTION MAN CATALOGUE", C_ACCENT2);
    ui_text_clip(F_SMALL, mx + 2 + ui_text_w(F_TINY, "ACTION MAN CATALOGUE") + 16, 260, mw - 280, sub, C_TEXT3);
    if (app.cat_pending && app.n > 0) ui_text_right(F_SMALL, CR, 260, "Loading more…", C_TEXT3);

    if (app.n == 0) {
        const int cxm = mx + mw / 2;
        if (app.cat_err[0]) {
            ui_text_center(F_TITLE, cxm, 430, "Could not load the catalogue", C_TEXT);
            ui_text_center(F_SM, cxm, 478, app.cat_err, C_TEXT3);
        } else if (app.search[0] && app.gen_loaded == app.gen && !app.cat_pending) {
            ui_text_center(F_HERO, cxm, 420, "No games match", C_TEXT);
            ui_text_center(F_SM, cxm, 498, "Press △ to change or clear the search.", C_TEXT3);
        } else if (app.gen_loaded == app.gen && !app.cat_pending && app.catalog_count == 0) {
            ui_text_center(F_H1, cxm, 430, "No catalogue on this console", C_TEXT);
            ui_text_center(F_SM, cxm, 498, "Reinstall the full release zip - catalog.jsonl must sit next to eboot.bin.", C_TEXT3);
        } else if (app.gen_loaded == app.gen && !app.cat_pending) {
            ui_text_center(F_H1, cxm, 430, "Nothing here yet", C_TEXT);
            ui_text_center(F_SM, cxm, 498, "Download a game from All Games - it shows up here.", C_TEXT3);
        } else {
            draw_skeleton_catalog();
        }
        if (app.inst_confirm) { draw_remove_confirm(); return; }
        hints[nh++] = (hint_t){"X", "Open game"};
        hints[nh++] = (hint_t){"L1/R1", "Tab"};
        hints[nh++] = (hint_t){"L2/R2", "Category"};
        hints[nh++] = (hint_t){"R3", "Music"};
        hints[nh++] = (hint_t){"△", "Search"};
        if (cat_is_in_ps5sx3()) hints[nh++] = (hint_t){"OPTIONS", "Downloads"};
        else hints[nh++] = (hint_t){"□", "Downloads"};
        if (app.search[0]) hints[nh++] = (hint_t){"O", "Clear search"};
        else if (app.cat_sel > 0) hints[nh++] = (hint_t){"O", "All games"};
        draw_hints(hints, nh);
        return;
    }

    /* poster wall: 8 x 3 compact posters (24 games per screen) */
    const int gap_x = GRID_GAP_X;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = GRID_COVER_H;
    const int row_gap = GRID_ROW_GAP;
    const int gy0 = GRID_Y0;

    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            int sel = (idx == app.sel);
            int x = mx + c * (card_w + gap_x);
            int y = gy0 + r * (cover_h + row_gap);
            int lift = sel ? 5 : 0;
            int px2 = x, py2 = y - lift;
            if (sel) {
                ui_round_rect(px2 + 4, py2 + cover_h - 6, card_w - 8, 26, 13, 0x88000000u);
                ui_round_rect_outline(px2 - 9, py2 - 9, card_w + 18, cover_h + 18, 24, 7, 0x30FF7A1Au);
                ui_round_rect_outline(px2 - 4, py2 - 4, card_w + 8, cover_h + 8, 20, 3, C_ACCENT2);
            }
            cover_entry_t* ce = it->media > 0 ? cover_find(it->media) : NULL;
            if (ce && ce->tex) {
                unsigned int age = SDL_GetTicks() - ce->born;
                if (ce->born && age < 240u) {
                    int a = (int)(255u * age / 240u);
                    if (a < 0) a = 0;
                    ui_img_draw_cover_alpha(ce->tex, ce->w, ce->h, px2, py2, card_w, cover_h, a);
                } else {
                    ui_img_draw_cover(ce->tex, ce->w, ce->h, px2, py2, card_w, cover_h);
                }
            } else {
                draw_cover_placeholder(px2, py2, card_w, cover_h, it->title);
            }
            if (!sel) ui_rect(px2, py2, card_w, cover_h, 0x22000000u);
            ui_gradient_v(px2, py2 + cover_h - 130, card_w, 130, 0x00000000u, 0xFA050506u);
            ui_rect(px2, py2, card_w, 1, 0x22FFFFFFu);
            ui_rect(px2, py2, 1, cover_h, 0x22FFFFFFu);
            ui_rect(px2 + card_w - 1, py2, 1, cover_h, 0x22FFFFFFu);

            /* top-right: region chip; top-left: state badge or "N VERSIONS" */
            {
                char pl[24];
                region_chip_text(it->region, pl, sizeof pl);
                int w2 = ui_text_w(F_TINY, pl) + 18;
                int bx = px2 + card_w - 10 - w2;
                ui_round_rect(bx, py2 + 10, w2, 26, 8, 0xCC08080Au);
                ui_round_rect_outline(bx, py2 + 10, w2, 26, 8, 1, 0x30FFFFFFu);
                ui_text(F_TINY, bx + 9, py2 + 10 + (26 - ui_text_h(F_TINY)) / 2 - 1, pl, C_ACCENT2);
            }
            if (it->state > 0) {
                const char* lbl = "IN GAMES";
                int w2 = ui_text_w(F_TINY, lbl) + 30;
                ui_round_rect(px2 + 10, py2 + 10, w2, 26, 8, 0xE6FF7A1Au);
                ui_circle((float)(px2 + 22), (float)(py2 + 23), 3.0f, C_DARK);
                ui_text(F_TINY, px2 + 30, py2 + 10 + (26 - ui_text_h(F_TINY)) / 2 - 1, lbl, C_DARK);
            } else if (it->nvar > 1) {
                char vb[24];
                snprintf(vb, sizeof vb, "%d VERSIONS", it->nvar);
                int w2 = ui_text_w(F_TINY, vb) + 22;
                ui_round_rect(px2 + 10, py2 + 10, w2, 26, 8, 0xCC1C1208u);
                ui_round_rect_outline(px2 + 10, py2 + 10, w2, 26, 8, 1, 0x80FF7A1Au);
                ui_text(F_TINY, px2 + 21, py2 + 10 + (26 - ui_text_h(F_TINY)) / 2 - 1, vb, C_ACCENT2);
            }

            ui_text_clip(F_SMALL, px2 + 10, py2 + cover_h - 56, card_w - 20, it->title,
                         sel ? C_TEXT : 0xFFE4E4E4u);
            char line2[128] = {0};
            uint32_t l2col = C_TEXT3;
            if (app.job_id > 0 && app.job_uid == it->id && app.job_state[0] && !job_terminal(app.job_state)) {
                if (!strcmp(app.job_state, "downloading")) {
                    int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
                    snprintf(line2, sizeof line2, "Downloading  %d%%", pct);
                } else if (!strcmp(app.job_state, "extract")) snprintf(line2, sizeof line2, "Extracting…");
                else if (!strcmp(app.job_state, "paused")) snprintf(line2, sizeof line2, "Paused");
                else snprintf(line2, sizeof line2, "Starting download…");
                l2col = C_ACCENT2;
            } else if (it->state == 1 || it->state == 2) {
                snprintf(line2, sizeof line2, "In PS5SX2 games folder");
                l2col = C_ACCENT2;
            } else if (it->date[0]) {
                fmt_date(it->date, line2, sizeof line2);
            }
            if (line2[0]) ui_text_clip(F_TINY, px2 + 10, py2 + cover_h - 30, card_w - 20, line2, l2col);
        }
    }

    /* thin position rail on the right edge */
    if (app.total > VIS_ROWS * COLS) {
        const int rx = CR + 10, rw = 4;
        const int ry = gy0, rh = VIS_ROWS * cover_h + (VIS_ROWS - 1) * row_gap;
        int rows_total = (app.total + COLS - 1) / COLS;
        if (rows_total < VIS_ROWS) rows_total = VIS_ROWS;
        ui_round_rect(rx, ry, rw, rh, 2, 0x1AFFFFFFu);
        int loaded_h = (int)((double)rh * (double)app.n / (double)app.total);
        if (loaded_h > rh) loaded_h = rh;
        if (loaded_h > 6) ui_round_rect(rx, ry, rw, loaded_h, 2, 0x2EFFFFFFu);
        int thumb_h = (int)((double)rh * (double)VIS_ROWS / (double)rows_total);
        if (thumb_h < 34) thumb_h = 34;
        if (thumb_h > rh) thumb_h = rh;
        int max_top = rows_total - VIS_ROWS;
        if (max_top < 1) max_top = 1;
        int tr = app.top_row;
        if (tr < 0) tr = 0;
        if (tr > max_top) tr = max_top;
        int ty = ry + (int)((double)(rh - thumb_h) * (double)tr / (double)max_top);
        ui_round_rect(rx - 2, ty, rw + 4, thumb_h, 3, C_ACCENT2);
    }

    if (app.inst_confirm) { draw_remove_confirm(); return; }
    hints[nh++] = (hint_t){"X", "Open game"};
    hints[nh++] = (hint_t){"L1/R1", "Tab"};
    hints[nh++] = (hint_t){"L2/R2", "Category"};
    hints[nh++] = (hint_t){"R3", "Music"};
    hints[nh++] = (hint_t){"△", "Search"};
    if (cat_is_in_ps5sx3()) {
        hints[nh++] = (hint_t){"□", "Remove"};
        hints[nh++] = (hint_t){"OPTIONS", "Downloads"};
    } else {
        hints[nh++] = (hint_t){"□", "Downloads"};
    }
    if (app.search[0]) hints[nh++] = (hint_t){"O", "Clear search"};
    else if (app.cat_sel > 0) hints[nh++] = (hint_t){"O", "All games"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ search overlay */

void draw_search_overlay(void) {
    ui_rect(0, 0, 1920, 1080, 0xC8050506u);
    int px = 260, py = 170, pw = 1400, ph = 740;
    ui_round_rect_grad(px, py, pw, ph, 26, 0xFF1C1C20u, 0xFF101012u);
    ui_round_rect_outline(px, py, pw, ph, 26, 1, C_LINE);

    ui_text(F_TINY, px + 54, py + 32, app.kb_path ? "CUSTOM PS5SX2 FOLDER" : "SEARCH GAMES", C_TEXT3);
    ui_text(F_TITLE, px + 54, py + 52, app.kb_path ? "Custom download folder" : "Find a game", C_TEXT);

    const int fx = px + 54, fy = py + 102, fw = pw - 108, fh = 64;
    ui_round_rect(fx, fy, fw, fh, 18, C_FIELD_OPEN);
    ui_round_rect_outline(fx, fy, fw, fh, 18, 1, 0x30FFFFFFu);
    if (app.search_edit[0]) {
        ui_text_clip(F_TITLE, fx + 26, fy + (fh - ui_text_h(F_TITLE)) / 2 - 1, fw - 60, app.search_edit, C_TEXT);
    } else {
        ui_text(F_MED, fx + 26, fy + (fh - ui_text_h(F_MED)) / 2 - 1,
                app.kb_path ? "/.../PCSX2" : "Type a game name below", C_MUTED);
    }
    if ((SDL_GetTicks() / 500) % 2 == 0 || !app.search_edit[0]) {
        int qw = app.search_edit[0] ? ui_text_w(F_TITLE, app.search_edit) : 0;
        int cx = fx + 26 + qw + 3;
        if (cx > fx + fw - 26) cx = fx + fw - 26;
        ui_rect(cx, fy + 14, 2, fh - 28, C_WHITE);
    }

    static const char* const KB_ROWS[4][10] = {
        {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
        {"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P"},
        {"A", "S", "D", "F", "G", "H", "J", "K", "L", "-"},
        {"Z", "X", "C", "V", "B", "N", "M", ".", "'", "DEL"},
    };
    static const char* const KB_PATH_ROWS[4][10] = {
        {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
        {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j"},
        {"k", "l", "m", "n", "o", "p", "q", "r", "s", "t"},
        {"u", "v", "w", "x", "y", "z", "/", "_", "-", "DEL"},
    };
    const char* const KB_BOTTOM[3] = {app.kb_path ? "SPACE" : "SPACE", "CLEAR", app.kb_path ? "SAVE" : "SEARCH"};
    const int kw = 120, kh = 66, gx = 10, gy = 10;
    const int grid_w = 10 * kw + 9 * gx;
    const int kx0 = px + (pw - grid_w) / 2;
    const int ky0 = py + 196;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            const char* k = app.kb_path ? KB_PATH_ROWS[r][c] : KB_ROWS[r][c];
            int x = kx0 + c * (kw + gx);
            int y = ky0 + r * (kh + gy);
            int sel = (app.search_kr == r && app.search_kc == c);
            int is_del = !strcmp(k, "DEL");
            if (sel) ui_round_rect(x - 3, y - 3, kw + 6, kh + 6, 18, 0xFFFFFFFFu);
            ui_round_rect(x, y, kw, kh, 15, sel ? C_ACCENT : (is_del ? 0x22FF7A1Au : C_FIELD));
            if (!sel) ui_round_rect_outline(x, y, kw, kh, 15, 1, 0x22FFFFFFu);
            uint32_t col = sel ? C_DARK : (is_del ? C_ACCENT2 : C_TEXT);
            int tw = ui_text_w(F_MED, k);
            ui_text(F_MED, x + (kw - tw) / 2, y + (kh - ui_text_h(F_MED)) / 2 - 1, k, col);
        }
    }

    const int by = ky0 + 4 * (kh + gy) + 8;
    const int bw[3] = {600, 290, 380};
    int bx = kx0;
    for (int c = 0; c < 3; c++) {
        int sel = (app.search_kr == 4 && app.search_kc == c);
        if (sel) ui_round_rect(bx - 3, by - 3, bw[c] + 6, kh + 6, 18, 0xFFFFFFFFu);
        ui_round_rect(bx, by, bw[c], kh, 15, sel ? C_ACCENT : (c == 2 ? 0x2B46D6B0u : C_FIELD));
        if (!sel) ui_round_rect_outline(bx, by, bw[c], kh, 15, 1, c == 2 ? 0x8046D6B0u : 0x22FFFFFFu);
        uint32_t col = sel ? C_DARK : (c == 2 ? C_GREEN : C_TEXT);
        int tw = ui_text_w(F_MED, KB_BOTTOM[c]);
        ui_text(F_MED, bx + (bw[c] - tw) / 2, by + (kh - ui_text_h(F_MED)) / 2 - 1, KB_BOTTOM[c], col);
        bx += bw[c] + gx;
    }

    hint_t hints[] = {
        {"X", "Select"}, {"□", "Delete"}, {"△", "Space"}, {"O", "Close"},
    };
    draw_hints(hints, 4);
}

/* ------------------------------------------------------------------ detail screen */

static void draw_info_row(int x, int y, int w, const char* label, const char* value, uint32_t vcol) {
    ui_text(F_TINY, x, y, label, C_TEXT3);
    ui_text_clip(F_BODY, x, y + 18, w, value, vcol);
    ui_rect(x, y + 56, w, 1, C_LINE2);
}

void draw_detail(void) {
    if (app.d.id > 0)
        draw_screen_bg(1000000 + app.d.id, app.d.id, 0x50, 0xA8050506u, 0xF0050506u);
    else
        draw_background();
    draw_topbar();
    if (!app.online) { draw_service_starting(); return; }

    if (app.d.id <= 0) {
        ui_text_center(F_H1, CX + CW / 2, 420, "Loading game…", C_TEXT);
        hint_t hints[] = {{"O", "Back"}};
        draw_hints(hints, 1);
        return;
    }

    detail_t* d = &app.d;
    /* cover */
    const int cvx = CX, cvy = 150, cvw = 360, cvh = 416;
    cover_entry_t* ce = cover_find(d->id);
    if (ce && ce->tex) {
        ui_round_rect(cvx - 8, cvy - 8, cvw + 16, cvh + 16, 22, 0x38000000u);
        ui_img_draw_cover(ce->tex, ce->w, ce->h, cvx, cvy, cvw, cvh);
    } else {
        draw_cover_placeholder(cvx, cvy, cvw, cvh, d->title);
    }
    ui_round_rect_outline(cvx, cvy, cvw, cvh, 10, 1, 0x33FFFFFFu);

    /* title + chips */
    const int tx = 520, tw = CR - tx;
    ui_round_rect(tx - 18, 131, 4, 15, 2, C_ACCENT);
    ui_text(F_TINY, tx, 128, "PS2 GAME  ·  DISC IMAGE", C_ACCENT2);
    int th = ui_text_wrap(F_H1, tx, 150, tw, 2, d->title, C_TEXT);
    int ty = 150 + th + 14;
    {
        int cx = tx;
        const char* chips[3];
        char b0[16], b1[16];
        snprintf(b0, sizeof b0, "%s", d->region[0] ? d->region : "PS2");
        snprintf(b1, sizeof b1, "%s", d->tid);
        chips[0] = "PS2";
        chips[1] = b0;
        chips[2] = b1;
        for (int i = 0; i < 3; i++) {
            if (!chips[i][0]) continue;
            int w2 = ui_text_w(F_TINY, chips[i]) + 22;
            ui_round_rect(cx, ty, w2, 30, 9, i == 0 ? C_ACCENT : 0x1FFFFFFF);
            ui_round_rect_outline(cx, ty, w2, 30, 9, 1, i == 0 ? 0x50FFFFFFu : 0x30FFFFFFu);
            ui_text(F_TINY, cx + 11, ty + (30 - ui_text_h(F_TINY)) / 2 - 1, chips[i],
                    i == 0 ? C_DARK : C_TEXT);
            cx += w2 + 10;
        }
        ty += 48;
    }

    if (d->valid) {
        /* regional / disc versions bundled under this title (left / right switches) */
        if (d->nvar > 1) {
            int vy = ty;
            ui_text(F_TINY, tx, vy + (34 - ui_text_h(F_TINY)) / 2 - 1, "VERSIONS", C_TEXT3);
            int vx = tx + ui_text_w(F_TINY, "VERSIONS") + 14;
            /* a title can carry up to 24 versions: show a window around the selection */
            const int maxp = 12;
            int start = d->vsel - maxp / 2;
            if (start < 0) start = 0;
            if (start > d->nvar - maxp) start = d->nvar - maxp;
            if (start < 0) start = 0;
            if (start > 0) {
                ui_text(F_TINY, vx, vy + (34 - ui_text_h(F_TINY)) / 2 - 1, "…", C_TEXT3);
                vx += ui_text_w(F_TINY, "…") + 10;
            }
            int end = start + maxp;
            if (end > d->nvar) end = d->nvar;
            for (int i = start; i < end; i++) {
                variant_t* v = &d->var[i];
                char lbl[40];
                snprintf(lbl, sizeof lbl, "%s", v->region[0] ? v->region : "PS2");
                int lw = ui_text_w(F_TINY, lbl) + 26;
                int sel = (i == d->vsel);
                ui_round_rect(vx, vy, lw, 34, 10, sel ? C_ACCENT : C_PANEL2);
                if (!sel) ui_round_rect_outline(vx, vy, lw, 34, 10, 1, C_LINE);
                ui_text(F_TINY, vx + 13, vy + (34 - ui_text_h(F_TINY)) / 2 - 1, lbl,
                        sel ? C_DARK : C_TEXT2);
                vx += lw + 8;
            }
            if (end < d->nvar) {
                char more[24];
                snprintf(more, sizeof more, "+%d", d->nvar - end);
                ui_text(F_TINY, vx + 4, vy + (34 - ui_text_h(F_TINY)) / 2 - 1, more, C_TEXT3);
            }
            ty += 46;
        }
        /* info grid (two columns) */
        char sz[32], dt[32], stv[72];
        fmt_bytes((double)d->size, sz, sizeof sz);
        fmt_date(d->date, dt, sizeof dt);
        int colw = (tw - 40) / 2;
        draw_info_row(tx, ty, colw, "SIZE", sz[0] ? sz : "—", C_TEXT);
        draw_info_row(tx + colw + 40, ty, colw, "RELEASED", dt[0] ? dt : "—", C_TEXT);
        ty += 76;
        draw_info_row(tx, ty, colw, "SERIAL", d->tid[0] ? d->tid : "—", C_TEXT);
        snprintf(stv, sizeof stv, "%s", state_text(d->state));
        if (d->state > 0 && d->drive[0]) {
            size_t sl = strlen(stv);
            snprintf(stv + sl, sizeof stv - sl, "  ·  %s",
                     !strcmp(d->drive, "ext1") ? "/mnt/ext1" : !strcmp(d->drive, "custom") ? "custom folder" : "internal");
        }
        draw_info_row(tx + colw + 40, ty, colw, "PS5SX2", stv, d->state > 0 ? C_ACCENT2 : C_TEXT2);
        ty += 76;
        ui_text(F_TINY, tx, ty, "SOURCE", C_TEXT3);
        ui_text_clip(F_SM, tx, ty + 20, tw, d->pkg, C_TEXT2);
        ty += 60;
    }

    /* download panel */
    int bx = tx, by = ty + 4, bw = tw, bh = 232;
    ui_round_rect_grad(bx, by, bw, bh, 20, 0xFF1C1C20u, 0xFF111113u);
    ui_round_rect_outline(bx, by, bw, bh, 20, 1, C_LINE);
    ui_round_rect(bx + 18, by + 20, 5, bh - 40, 3, C_ACCENT);

    int mine = (app.job_id > 0 && app.job_uid == d->uid && app.job_state[0] && !job_terminal(app.job_state));
    if (!d->valid) {
        ui_text(F_TINY, bx + 46, by + 24, "LOADING", C_ACCENT2);
        draw_progress_indeterminate(bx + 46, by + 70, bw - 80, 10, C_ACCENT2);
    } else if (mine) {
        ui_text(F_TINY, bx + 46, by + 24, "DOWNLOADING INTO PS5SX2 GAMES FOLDER", C_ACCENT2);
        if (!strcmp(app.job_state, "downloading") && app.job_total > 0) {
            double frac = app.job_got / app.job_total;
            int pct = (int)(frac * 100.0);
            ui_text(F_TITLE, bx + 46, by + 44, "Downloading", C_TEXT);
            draw_progress_pill(bx + 46, by + 92, bw - 80, 14, frac, C_ACCENT2);
            char g1[32], g2[32], line[200], eta[32] = "";
            fmt_bytes(app.job_got, g1, sizeof g1);
            fmt_bytes(app.job_total, g2, sizeof g2);
            double sp = app.job_speed;
            if (sp <= 1.0) {
                for (int i = 0; i < app.ndl; i++)
                    if (app.dl[i].uid == d->uid && app.dl[i].speed > 1.0) sp = app.dl[i].speed;
            }
            char sps[32] = "";
            if (sp > 1.0) {
                fmt_bytes(sp, sps, sizeof sps);
                fmt_eta(app.job_total - app.job_got, sp, eta, sizeof eta);
            }
            if (sps[0])
                snprintf(line, sizeof line, "%d%%  ·  %s / %s  ·  %s/s%s%s", pct, g1, g2, sps,
                         eta[0] ? "  ·  " : "", eta[0] ? eta : "");
            else snprintf(line, sizeof line, "%d%%  ·  %s / %s", pct, g1, g2);
            ui_text(F_SM, bx + 46, by + 118, line, C_TEXT2);
            if (app.job_msg[0]) ui_text_clip(F_SMALL, bx + 46, by + 146, bw - 80, app.job_msg, C_ACCENT2);
        } else if (!strcmp(app.job_state, "paused")) {
            double frac = app.job_total > 0 ? app.job_got / app.job_total : 0;
            ui_text(F_TITLE, bx + 46, by + 44, "Paused", C_AMBER);
            draw_progress_pill(bx + 46, by + 92, bw - 80, 14, frac, C_AMBER);
            char line[128], g1[32], g2[32];
            fmt_bytes(app.job_got, g1, sizeof g1);
            fmt_bytes(app.job_total, g2, sizeof g2);
            snprintf(line, sizeof line, "Paused at %d%%  ·  %s / %s", (int)(frac * 100.0), g1, g2);
            ui_text(F_SM, bx + 46, by + 118, line, C_TEXT2);
        } else {
            ui_text(F_TITLE, bx + 46, by + 44,
                    !strcmp(app.job_state, "extract") ? "Extracting game…" : "Starting download…", C_TEXT);
            draw_progress_indeterminate(bx + 46, by + 92, bw - 80, 10, C_ACCENT2);
            if (app.job_msg[0]) ui_text(F_SM, bx + 46, by + 118, app.job_msg, C_TEXT2);
        }
        ui_text_clip(F_SMALL, bx + 46, by + 186, bw - 80,
                     "The archive extracts its disc image into the PS5SX2 games folder, then the archive is deleted.",
                     C_TEXT3);
    } else if (d->state == 1) {
        ui_circle((float)(bx + 52), (float)(by + 56), 10.0f, C_ACCENT2);
        ui_text(F_TINY, bx + 78, by + 24, "PS5SX2", C_TEXT3);
        ui_text(F_TITLE, bx + 78, by + 44, "In PS5SX2 games folder", C_ACCENT2);
        ui_text(F_SM, bx + 46, by + 110,
                "The disc image is in place. Open PS5SX2 - it appears on the shelf.", C_TEXT2);
        ui_text_clip(F_SMALL, bx + 46, by + 186, bw - 80,
                     "To delete it, open the In PS5SX2 category and press □.", C_TEXT3);
    } else {
        char sz[32];
        fmt_bytes((double)d->size, sz, sizeof sz);
        ui_text(F_TINY, bx + 46, by + 24, "READY TO DOWNLOAD", C_ACCENT2);
        ui_text(F_TITLE, bx + 46, by + 44, sz[0] ? sz : "Disc archive", C_TEXT);
        ui_text(F_SM, bx + 46, by + 96,
                "Press X - choose internal, external /mnt/ext0, external /mnt/ext1 or the custom folder.", C_TEXT2);
        ui_text(F_SM, bx + 46, by + 124,
                "The archive downloads, extracts the disc image into that PS5SX2 games folder, then is deleted.", C_TEXT2);
        {
            char line[240];
            if (app.custom_root[0])
                snprintf(line, sizeof line, "Destinations: internal, /mnt/ext0, /mnt/ext1 or custom  ·  games/%s.iso", d->fn);
            else if (app.ext_drive0_ok || app.ext_drive1_ok)
                snprintf(line, sizeof line, "Destinations: internal storage, /mnt/ext0 or /mnt/ext1  ·  games/%s.iso", d->fn);
            else
                snprintf(line, sizeof line, "Target: /data/PCSX2/games/%s.iso", d->fn);
            ui_text_clip(F_SMALL, bx + 46, by + 168, bw - 80, line, C_TEXT3);
        }
    }
    if (app.notice[0] && SDL_GetTicks() - app.notice_ms < 6000) {
        ui_text_clip(F_SM, bx + 46, by + bh - 36, bw - 80, app.notice, C_AMBER);
    }

    hint_t hints[8];
    int nh = 0;
    if (mine) {
        hints[nh++] = (hint_t){"X", !strcmp(app.job_state, "paused") ? "Resume" : "Pause"};
        hints[nh++] = (hint_t){"□", "Cancel download"};
    } else {
        if (d->valid && d->state == 0) hints[nh++] = (hint_t){"X", "Download game"};
        if (d->valid && d->nvar > 1) hints[nh++] = (hint_t){"←/→", "Version"};
        hints[nh++] = (hint_t){"□", "Downloads"};
    }
    hints[nh++] = (hint_t){"L1/R1", "Tab"};
    hints[nh++] = (hint_t){"R3", "Music"};
    hints[nh++] = (hint_t){"O", "Back"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ downloads screen */

static uint32_t dl_state_color(const char* st) {
    if (!strcmp(st, "done")) return C_GREEN;
    if (!strcmp(st, "failed")) return C_RED;
    if (!strcmp(st, "paused")) return C_AMBER;
    if (!strcmp(st, "cancelled")) return C_MUTED;
    return C_ACCENT2;
}

static const char* dl_state_label(const char* st) {
    if (!strcmp(st, "done")) return "DONE";
    if (!strcmp(st, "failed")) return "FAILED";
    if (!strcmp(st, "paused")) return "PAUSED";
    if (!strcmp(st, "cancelled")) return "CANCELLED";
    if (!strcmp(st, "rap")) return "RAP";
    if (!strcmp(st, "extract")) return "EXTRACTING";
    if (!strcmp(st, "queued")) return "QUEUED";
    return "DOWNLOADING";
}

/* delete confirmation for the "In PS5SX2" category: X removes, O keeps it */
static void draw_remove_confirm(void) {
    ui_rect(0, 0, 1920, 1080, 0xD8050506u);
    const int pw = 1000, ph = 430;
    const int px = (1920 - pw) / 2, py = 300;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 56, iw = pw - 112;
    int deleting = app.inst_confirm == 2;
    ui_text(F_TINY, ix, py + 38, "PS5SX2  ·  REMOVE GAME", C_ACCENT2);
    ui_text(F_H1, ix, py + 60, deleting ? "Removing…" : "Remove this game?", C_TEXT);

    ui_round_rect(ix, py + 146, iw, 88, 16, 0x14FFFFFFu);
    ui_round_rect_outline(ix, py + 146, iw, 88, 16, 1, 0x22FFFFFFu);
    ui_text_clip(F_MED, ix + 24, py + 146 + 14, iw - 48, app.rm_title, C_TEXT);
    {
        char tl[128];
        snprintf(tl, sizeof tl, "%s  ·  disc image in the PS5SX2 games folder", app.rm_tid[0] ? app.rm_tid : "PS2 game");
        ui_text_clip(F_SMALL, ix + 24, py + 146 + 48, iw - 48, tl, C_TEXT3);
    }

    ui_text_wrap(F_SM, ix, py + 252, iw, 2,
                 "Everything is deleted from PS5SX2: the disc image (or game folder) for this title in the games "
                 "folder. It leaves the PS5SX2 shelf and the space is freed. This cannot be undone.",
                 C_TEXT3);

    if (!deleting) {
        const char* lbl = "Remove game";
        int bw = ui_text_w(F_MED, lbl) + 76;
        if (bw < 280) bw = 280;
        const int bh = 56;
        int bx = px + pw - 56 - bw, by = py + ph - 92;
        ui_round_rect(bx, by, bw, bh, 28, C_WHITE);
        ui_round_rect_outline(bx, by, bw, bh, 28, 1, 0x50FFFFFFu);
        ui_text(F_MED, bx + (bw - ui_text_w(F_MED, lbl)) / 2, by + (bh - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
    } else {
        double t = now_sec();
        for (int i = 0; i < 3; i++) {
            int a = 70 + (int)(185.0 * (0.5 + 0.5 * sin(t * 6.0 - (double)i * 0.8)));
            ui_circle((float)(px + pw - 84 + i * 14), (float)(py + ph - 64), 4.0f,
                      ((uint32_t)a << 24) | 0xFF7A1Au);
        }
    }

    hint_t hints[2];
    int nh = 0;
    if (!deleting) {
        hints[nh++] = (hint_t){"X", "Remove game"};
        hints[nh++] = (hint_t){"O", "Keep it"};
    } else {
        hints[nh++] = (hint_t){"↑↓", "Please wait"};
    }
    draw_hints(hints, nh);
}

void draw_downloads(void) {
    draw_background();
    draw_topbar();
    if (!app.online) { draw_service_starting(); return; }

    ui_text(F_H1, CX, 116, "Downloads", C_TEXT);
    ui_text(F_TINY, CX + 2, 184, "ACTION MAN  ·  PS5SX2", C_ACCENT2);
    {
        char sub[280];
        if (app.ndl_active > 0) {
            snprintf(sub, sizeof sub,
                     "%d active  ·  %d in this session  ·  downloads land in the PS5SX2 games folder",
                     app.ndl_active, app.ndl);
        } else {
            snprintf(sub, sizeof sub, "%d in this session  ·  downloads land in the PS5SX2 games folder", app.ndl);
        }
        ui_text_clip(F_SM, CX + 2 + ui_text_w(F_TINY, "ACTION MAN  ·  PS5SX2") + 16, 179, CW - 240, sub, C_TEXT3);
    }

    int trow = 184;
    if (app.rm_note[0] && (unsigned int)(SDL_GetTicks() - app.rm_note_ms) < 6000u) {
        ui_text_right_clip(F_SM, CR, trow, 760, app.rm_note, app.rm_note_err ? C_RED : C_GREEN);
    } else if (app.ndl > 0) {
        int nact = 0, npause = 0, ndone = 0, nfail = 0;
        for (int i = 0; i < app.ndl; i++) {
            const char* st = app.dl[i].state;
            if (!strcmp(st, "done")) ndone++;
            else if (!strcmp(st, "failed")) nfail++;
            else if (!strcmp(st, "cancelled")) continue;
            else if (!strcmp(st, "paused")) npause++;
            else nact++;
        }
        char sm[160];
        snprintf(sm, sizeof sm, "%d active  ·  %d paused  ·  %d done  ·  %d failed", nact, npause, ndone, nfail);
        ui_text_right(F_SM, CR, trow, sm, C_TEXT3);
    }

    const int x = CX, w = CW, row_h = DL_ROW_H, gap = DL_ROW_GAP, y0 = DL_Y0;
    const int max_rows = DL_MAX_ROWS;

    {
        if (app.ndl == 0) {
            const int py = y0, ph = 640;
            ui_round_rect_grad(x, py, w, ph, 24, 0xFF1A1A1Eu, 0xFF101012u);
            ui_round_rect_outline(x, py, w, ph, 24, 1, C_LINE);
            ui_text_center(F_TITLE, 960, py + 276, "No downloads yet", C_TEXT2);
            ui_text_center(F_SM, 960, py + 326, "Open a game in the Store, pick a download link and press X.", C_TEXT3);
        } else {
            int sel = 0;
            for (int i = 0; i < app.ndl; i++)
                if (app.dl[i].id == app.dl_sel_id) { sel = i; break; }
            if (sel >= app.ndl) sel = app.ndl - 1;
            if (sel < 0) sel = 0;
            if (app.dl_sel_id != app.dl[sel].id) app.dl_sel_id = app.dl[sel].id;
            int first = 0;
            if (sel >= max_rows) first = sel - max_rows + 1;
            int n = max_rows;
            if (first + n > app.ndl) n = app.ndl - first;
            for (int r = 0; r < n; r++) {
                int i = first + r;
                dl_item_t* d = &app.dl[i];
                int is_sel = (i == sel);
                int y = y0 + r * (row_h + gap);
                uint32_t accent = dl_state_color(d->state);
                if (is_sel) ui_round_rect_outline(x - 4, y - 4, w + 8, row_h + 8, 20, 2, 0x38FF7A1Au);
                ui_round_rect_grad(x, y, w, row_h, 16, is_sel ? 0xFF23232Au : 0xFF1B1B20u,
                                   is_sel ? 0xFF111113u : 0xFF101012u);
                ui_round_rect_outline(x, y, w, row_h, 16, is_sel ? 2 : 1,
                                      is_sel ? C_ACCENT2 : 0x1FFFFFFFu);
                ui_round_rect(x + 14, y + 14, 4, row_h - 28, 2, accent);

                char title[200];
                if (d->title[0]) snprintf(title, sizeof title, "%s", d->title);
                else if (d->tid[0]) snprintf(title, sizeof title, "%s", d->tid);
                else snprintf(title, sizeof title, "Download #%d", d->id);

                const char* lbl = dl_state_label(d->state);
                int lw = ui_text_w(F_TINY, lbl) + 24;
                int pill_y = y + (row_h - 28) / 2;
                ui_round_rect(x + w - 24 - lw, pill_y, lw, 28, 9, 0x44000000u | (accent & 0xFFFFFFu));
                ui_round_rect_outline(x + w - 24 - lw, pill_y, lw, 28, 9, 1, 0x44000000u | (accent & 0xFFFFFFu));
                ui_text(F_TINY, x + w - 24 - lw + 12, pill_y + (28 - ui_text_h(F_TINY)) / 2 - 1, lbl, accent);

                double frac = d->total > 0 ? d->got / d->total : 0;
                if (frac < 0) frac = 0;
                if (frac > 1) frac = 1;
                int pct = (int)(frac * 100.0 + 0.5);
                int avail = (x + w - 24 - lw - 20) - (x + 34);
                if (avail < 120) avail = 120;
                ui_text_clip(F_MED, x + 34, y + 10, avail, title, C_TEXT);

                char meta[320];
                meta[0] = 0;
                if (!strcmp(d->state, "downloading") || !strcmp(d->state, "paused")) {
                    char g1[32], g2[32], sps[32] = "", eta[32] = "";
                    fmt_bytes(d->got, g1, sizeof g1);
                    fmt_bytes(d->total, g2, sizeof g2);
                    if (d->speed > 1.0) {
                        fmt_bytes(d->speed, sps, sizeof sps);
                        fmt_eta(d->total - d->got, d->speed, eta, sizeof eta);
                    }
                    if (sps[0])
                        snprintf(meta, sizeof meta, "%s  ·  %d%%  ·  %s/s%s%s", d->tid, pct, sps,
                                 eta[0] ? "  ·  " : "", eta[0] ? eta : "");
                    else snprintf(meta, sizeof meta, "%s  ·  %d%%  ·  %s / %s", d->tid, pct, g1, g2);
                } else if (!strcmp(d->state, "failed")) {
                    snprintf(meta, sizeof meta, "%s  ·  %s", d->tid, d->error[0] ? d->error : d->message);
                } else {
                    snprintf(meta, sizeof meta, "%s  ·  %s", d->tid, d->message[0] ? d->message : d->state);
                }
                ui_text_clip(F_SMALL, x + 34, y + 40, w - 68 - 30, meta,
                             !strcmp(d->state, "failed") ? C_RED : C_TEXT2);

                if (!strcmp(d->state, "downloading") || !strcmp(d->state, "paused"))
                    draw_progress_pill(x + 34, y + 64, w - 68, 6, frac, accent);
                else if (!strcmp(d->state, "done"))
                    draw_progress_pill(x + 34, y + 64, w - 68, 6, 1.0, C_GREEN);
                else
                    ui_round_rect(x + 34, y + 64, w - 68, 6, 3, 0x1AFFFFFFu);
            }
            if (app.ndl > max_rows)
                ui_text_right(F_TINY, CR, 280, "D-pad scrolls the list", C_TEXT3);
        }
    }

    hint_t hints[8];
    int nh = 0;
    if (app.ndl > 0) {
        int sel = 0;
        for (int i = 0; i < app.ndl; i++)
            if (app.dl[i].id == app.dl_sel_id) { sel = i; break; }
        if (sel >= app.ndl) sel = app.ndl - 1;
        if (sel < 0) sel = 0;
        const char* st = app.dl[sel].state;
        if (!strcmp(st, "paused")) hints[nh++] = (hint_t){"X", "Resume"};
        else if (!job_terminal(st)) hints[nh++] = (hint_t){"X", "Pause"};
        if (!job_terminal(st)) hints[nh++] = (hint_t){"□", "Cancel"};
        if (app.ndl > 1) hints[nh++] = (hint_t){"↑↓", "Select"};
    }
    hints[nh++] = (hint_t){"R3", "Music"};
    hints[nh++] = (hint_t){"L1/R1", "Tab"};
    hints[nh++] = (hint_t){"O", "Back"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ drive picker (download destination) */

/* Cross on the detail screen opens this: choose which drive's PS5SX2 games
   folder receives the download - the internal data partition (original path),
   an external drive mounted at /mnt/ext0, an external drive mounted at
   /mnt/ext1, or the custom folder. */
void draw_drive_picker(void) {
    ui_rect(0, 0, 1920, 1080, 0xD8050506u);
    const int pw = 1260, ph = 640;
    const int px = (1920 - pw) / 2, py = 220;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 56, iw = pw - 112;

    ui_text(F_TINY, ix, py + 38, "PS5SX2  ·  DOWNLOAD DESTINATION", C_ACCENT2);
    ui_text(F_H1, ix, py + 58, "Where should it go?", C_TEXT);
    {
        char sub[300];
        if (app.d.nvar > 1)
            snprintf(sub, sizeof sub, "%.140s  ·  %s version  ·  %s", app.d.title,
                     app.d.region[0] ? app.d.region : "selected", app.d.tid);
        else
            snprintf(sub, sizeof sub, "%.150s  ·  %s", app.d.title, app.d.tid);
        ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
    }

    const int gap = 20;
    const int cw = (iw - 2 * gap) / 4, ch = 300, cy = py + 186;
    for (int i = 0; i < 4; i++) {
        int sel = (app.drive_sel == i);
        int avail;
        if (i == 0) avail = 1;
        else if (i == 1) avail = app.ext_drive0_ok;
        else if (i == 2) avail = app.ext_drive1_ok;
        else avail = (app.custom_root[0] && app.custom_ok);
        int cx = ix + i * (cw + gap);
        ui_round_rect(cx, cy, cw, ch, 20, sel ? 0xFF26262Du : C_PANEL);
        ui_round_rect_outline(cx, cy, cw, ch, 20, sel ? 3 : 1,
                              sel ? C_ACCENT : (avail ? C_LINE : 0x18FFFFFFu));
        ui_round_rect(cx + 24, cy + 24, 5, ch - 48, 2, sel ? C_ACCENT : (avail ? C_LINE : 0x18FFFFFFu));
        const int tx = cx + 48, tw2 = cw - 72;
        const char* kicker = i == 0 ? "INTERNAL STORAGE" : i == 1 ? "EXTERNAL SSD / USB (ext0)" : i == 2 ? "EXTERNAL SSD / USB (ext1)" : "CUSTOM FOLDER";
        const char* title = i == 0 ? "PS5 internal drive" : i == 1 ? "External drive (/mnt/ext0)" : i == 2 ? "External drive (/mnt/ext1)" : "Custom folder";
        ui_text(F_TINY, tx, cy + 28, kicker, avail ? C_ACCENT2 : C_MUTED);
        ui_text(F_TITLE, tx, cy + 52, title, avail ? C_TEXT : C_TEXT3);
        if (i == 3) {
            if (app.custom_root[0]) {
                ui_text(F_SMALL, tx, cy + 108, "PS5SX2 folder", C_TEXT3);
                ui_text_clip(F_SMALL, tx, cy + 130, tw2, app.custom_root, C_TEXT2);
            } else {
                ui_text(F_SMALL, tx, cy + 108, "No folder set", C_TEXT3);
                ui_text_clip(F_SMALL, tx, cy + 130, tw2, "Press Square to type a path", C_AMBER);
            }
        } else {
            ui_text(F_SMALL, tx, cy + 108, "PS5SX2 games folder", C_TEXT3);
            ui_text_clip(F_SMALL, tx, cy + 130, tw2,
                         i == 0 ? "/data/PCSX2/games"
                         : i == 1 ? "/mnt/ext0/PCSX2/games"
                         : "/mnt/ext1/PCSX2/games",
                         avail ? C_TEXT2 : C_MUTED);
        }
        {
            const char* st;
            uint32_t sc;
            if (i == 0) {
                if (app.emu_int) { st = "PS5SX2 detected here"; sc = C_GREEN; }
                else { st = "Original location - created on download"; sc = C_TEXT3; }
            } else if (i == 1) {
                if (!app.ext_drive0_ok) { st = "Not detected - connect / mount /mnt/ext0"; sc = C_AMBER; }
                else if (app.emu_ext0) { st = "PS5SX2 detected here"; sc = C_GREEN; }
                else { st = "Drive mounted - PS5SX2 not found here"; sc = C_TEXT3; }
            } else if (i == 2) {
                if (!app.ext_drive1_ok) { st = "Not detected - connect / mount /mnt/ext1"; sc = C_AMBER; }
                else if (app.emu_ext1) { st = "PS5SX2 detected here"; sc = C_GREEN; }
                else { st = "Drive mounted - PS5SX2 not found here"; sc = C_TEXT3; }
            } else if (!app.custom_root[0]) {
                st = "Press Square to type the folder path";
                sc = C_AMBER;
            } else if (app.emu_custom) {
                st = "PS5SX2 detected here";
                sc = C_GREEN;
            } else if (app.custom_ok) {
                st = "Folder reachable - created on download";
                sc = C_TEXT3;
            } else {
                st = "Folder not found - press Square to fix the path";
                sc = C_AMBER;
            }
            ui_text_clip(F_SM, tx, cy + ch - 60, tw2, st, sc);
        }
    }
    ui_text(F_SMALL, ix, py + ph - 96,
            "Games already on any drive or folder are always detected.", C_TEXT3);
    if (app.notice[0] && SDL_GetTicks() - app.notice_ms < 6000)
        ui_text_clip(F_SM, ix, py + ph - 66, iw, app.notice, C_AMBER);

    hint_t hints[4];
    int nh = 0;
    hints[nh++] = (hint_t){"←/→", "Choose drive"};
    hints[nh++] = (hint_t){"X", "Download here"};
    hints[nh++] = (hint_t){"\xE2\x96\xA1", "Custom folder"};
    hints[nh++] = (hint_t){"O", "Cancel"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ update prompt */

void draw_update_prompt(void) {
    ui_rect(0, 0, 1920, 1080, 0xD8050506u);
    const int px = 300, py = 118, pw = 1320, ph = 840;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 64, iw = pw - 128;

    ui_text(F_TINY, ix, py + 40, "SOFTWARE UPDATE", C_ACCENT2);
    char vtag[96];
    snprintf(vtag, sizeof vtag, "%s",
             app.upd_prompt_version[0] ? app.upd_prompt_version : app.upd_version);
    if (!vtag[0]) snprintf(vtag, sizeof vtag, "new version");
    {
        int vw = ui_text_w(F_MED, vtag) + 44;
        int vx = px + pw - 64 - vw, vy = py + 56;
        ui_round_rect(vx, vy, vw, 44, 22, 0x1FFFFFFFu);
        ui_round_rect_outline(vx, vy, vw, 44, 22, 1, 0x38FFFFFFu);
        ui_text(F_MED, vx + 22, vy + (44 - ui_text_h(F_MED)) / 2 - 1, vtag, C_TEXT);
    }

    int ready = !strcmp(app.upd_state, "ready");

    if (app.upd_prompt_mode == 0) {
        const char* title = ready ? "Update ready to install" : "Update available";
        if (app.upd_action_err[0] && !ready) title = "Update failed";
        ui_text(F_H1, ix, py + 64, title, C_TEXT);

        char sub[260];
        if (ready)
            snprintf(sub, sizeof sub, "You are on v%s  ·  %s is downloaded and waiting to be installed",
                     APP_VERSION, vtag);
        else
            snprintf(sub, sizeof sub, "You are on v%s  ·  %s is available from GitHub", APP_VERSION, vtag);
        ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
        ui_rect(ix, py + 176, iw, 1, C_LINE2);

        ui_text(F_TINY, ix, py + 196, "WHAT CHANGED", C_TEXT3);
        const int ny = py + 232, line_h = 34;
        int maxs = app.upd_nlines - UPD_VIS_LINES;
        if (maxs < 0) maxs = 0;
        int top = app.upd_notes_scroll;
        if (top > maxs) top = maxs;
        if (top < 0) top = 0;
        if (app.upd_nlines == 0) {
            ui_text(F_SM, ix, ny, "No release notes were published for this update.", C_TEXT3);
        } else {
            for (int i = 0; i < UPD_VIS_LINES && top + i < app.upd_nlines; i++) {
                const char* ln = app.upd_lines[top + i];
                if (!ln || !ln[0]) continue;
                int head = app.upd_line_head[top + i] ? 1 : 0;
                ui_text_clip(head ? F_MED : F_SM, ix, ny + i * line_h, iw - 26, ln,
                             head ? C_TEXT : C_TEXT2);
            }
            if (maxs > 0) {
                const int sbx = px + pw - 44;
                ui_round_rect(sbx, ny, 6, UPD_VIS_LINES * line_h, 3, 0x1AFFFFFFu);
                int thumb = (UPD_VIS_LINES * line_h) * UPD_VIS_LINES / app.upd_nlines;
                if (thumb < 34) thumb = 34;
                int ty = ny + ((UPD_VIS_LINES * line_h) - thumb) * top / maxs;
                ui_round_rect(sbx, ty, 6, thumb, 3, 0xB8FFFFFFu);
            }
        }
        if (app.upd_action_err[0])
            ui_text_clip(F_SM, ix, py + ph - 146, iw, app.upd_action_err, C_AMBER);
        if (maxs > 0)
            ui_text(F_SMALL, ix, py + ph - 62, "D-pad Up / Down scrolls the release notes", C_TEXT3);
        else if (ready)
            ui_text(F_SMALL, ix, py + ph - 62,
                    "Installing closes ActionSTORE PS2 - open it again from the home screen when you get the notification",
                    C_TEXT3);

        /* prominent in-panel install button */
        {
            const char* lbl = ready ? "Install update" : "Download & install";
            int bw = ui_text_w(F_MED, lbl) + 96;
            if (bw < 280) bw = 280;
            const int bh = 56;
            int bx = px + pw - 64 - bw, by = py + ph - 106;
            ui_round_rect_grad(bx, by, bw, bh, 28, 0xFFFF8A2Au, C_ACCENT);
            ui_round_rect_outline(bx, by, bw, bh, 28, 1, 0x50FFFFFFu);
            ui_text(F_MED, bx + (bw - ui_text_w(F_MED, lbl)) / 2, by + (bh - ui_text_h(F_MED)) / 2 - 1, lbl,
                    C_DARK);
        }

        hint_t hints[4];
        int nh = 0;
        hints[nh++] = (hint_t){"X", ready ? "Install update" : "Download & install"};
        hints[nh++] = (hint_t){"O", "Later"};
        if (maxs > 0) hints[nh++] = (hint_t){"↑↓", "Scroll"};
        draw_hints(hints, nh);
        return;
    }

    /* ---- mode 1: installing ---- */
    const char* state = app.upd_state;
    const char* title = "Preparing update";
    if (app.upd_apply_sent) title = "Installing update";
    else if (!strcmp(state, "downloading")) title = "Downloading update";
    else if (!strcmp(state, "extracting")) title = "Unpacking update";
    else if (ready) title = "Installing update";
    ui_text(F_H1, ix, py + 64, title, C_TEXT);

    char sub[280];
    unsigned int apply_age = (app.upd_apply_sent && app.upd_apply_at)
                                 ? (unsigned int)(SDL_GetTicks() - app.upd_apply_at) : 0;
    if (app.upd_apply_sent && apply_age > 30000u)
        snprintf(sub, sizeof sub, "The update is installing  ·  ActionSTORE PS2 will close  ·  open it again when the notification appears");
    else if (app.upd_apply_sent)
        snprintf(sub, sizeof sub, "%s is installing  ·  ActionSTORE PS2 will close, then open it again", vtag);
    else if (ready)
        snprintf(sub, sizeof sub, "%s is downloaded  ·  waiting for active downloads to finish, then installing", vtag);
    else if (!strcmp(state, "extracting"))
        snprintf(sub, sizeof sub, "Unpacking %s  ·  the update installs next and the app closes", vtag);
    else if (!strcmp(state, "downloading"))
        snprintf(sub, sizeof sub, "Fetching %s from GitHub  ·  the update installs next and the app closes", vtag);
    else if (!strcmp(state, "error"))
        snprintf(sub, sizeof sub, "%s could not be installed", vtag);
    else
        snprintf(sub, sizeof sub, "Starting the %s download…", vtag);
    ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
    ui_rect(ix, py + 176, iw, 1, C_LINE2);

    const int bx = ix, bw = iw, by = py + 300;
    if (!strcmp(state, "error")) {
        ui_text_wrap(F_SM, bx, by, bw, 4,
                     app.upd_action_err[0] ? app.upd_action_err
                                           : (app.upd_msg[0] ? app.upd_msg : "The update could not be completed."),
                     C_AMBER);
    } else {
        double frac = 0.0;
        uint32_t col = C_WHITE;
        int pct = -1;
        if (app.upd_apply_sent || ready) {
            frac = 1.0;
            col = C_GREEN;
            pct = 100;
        } else if (!strcmp(state, "downloading")) {
            if (app.upd_total > 0) frac = app.upd_got / app.upd_total;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            pct = (int)(frac * 100.0 + 0.5);
        } else if (!strcmp(state, "extracting")) {
            frac = 0.2 + 0.6 * (0.5 + 0.5 * sin(now_sec() * 2.4));
            col = C_AMBER;
        }
        draw_progress_pill(bx, by, bw, 16, frac, col);
        char line[160];
        if (!strcmp(state, "downloading") && app.upd_total > 0) {
            char a[32], b[32];
            fmt_bytes(app.upd_got, a, sizeof a);
            fmt_bytes(app.upd_total, b, sizeof b);
            snprintf(line, sizeof line, "%s / %s  ·  %d%%", a, b, pct);
        } else if (app.upd_apply_sent) {
            snprintf(line, sizeof line, "%s", apply_age > 30000u ? "Installing - open ActionSTORE PS2 again when it closes"
                                                                   : "Installing · the app will close");
        } else if (ready) {
            snprintf(line, sizeof line, "Ready to install · waiting for downloads to finish");
        } else if (!strcmp(state, "extracting")) {
            snprintf(line, sizeof line, "Unpacking the update package…");
        } else if (!strcmp(state, "downloading")) {
            snprintf(line, sizeof line, "%d%%", pct < 0 ? 0 : pct);
        } else {
            snprintf(line, sizeof line, "Starting download…");
        }
        ui_text(F_SM, bx, by + 36, line, C_TEXT2);
    }

    hint_t hints[2];
    int nh = 0;
    if (!strcmp(state, "error")) hints[nh++] = (hint_t){"X", "Back"};
    if (!app.upd_apply_sent && !ready) hints[nh++] = (hint_t){"O", "Hide"};
    draw_hints(hints, nh);
}
