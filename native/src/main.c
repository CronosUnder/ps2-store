// ActionSTORE PS2 - main loop.
#define _GNU_SOURCE
#include "app.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static void draw_frame(double* fade_t0, int* fade_screen, Uint32 now) {
    ui_begin();
    if (app.screen != *fade_screen) {
        *fade_screen = app.screen;
        *fade_t0 = now_sec();
    }
    if (app.screen == SCR_CATALOG) draw_catalog();
    else if (app.screen == SCR_DETAIL) draw_detail();
    else draw_downloads();
    if (app.search_open) draw_search_overlay();
    if (app.upd_prompt_open) draw_update_prompt();
    if (app.drive_pick) draw_drive_picker();
    {
        double fdt = now_sec() - *fade_t0;
        (void)now;
        if (fdt >= 0.0 && fdt < 0.22) {
            int fa = (int)(215.0 * (1.0 - fdt / 0.22));
            if (fa > 0) ui_rect(0, 0, 1920, 1080, ((uint32_t)fa << 24));
        }
    }
    ui_end();
}

int main(void) {
    mkdir_p_simple(EGL_ROOT);
    mkdir_p_simple(LOG_FALLBACK_DIR);
    {
        char old[256];
        snprintf(old, sizeof old, "%s.old", LOG_FILE);
        rename(LOG_FILE, old);
        snprintf(old, sizeof old, "%s.old", LOG_FALLBACK_FILE);
        rename(LOG_FALLBACK_FILE, old);
    }
    logmsg("ActionSTORE PS2 %s booting", APP_VERSION);
    ime_preload(); /* load libSceImeDialog while the title's credentials are clean */
    core_seed_catalog();
    memset(&app, 0, sizeof app);
    app.gen = 1;
    app.dl_sel_id = 0;
    core_load_conf();

    if (ui_init() != 0) { logmsg("ui_init failed"); return 1; }
    g_brand_tex = ui_img_load(brand_ps2_png, brand_ps2_png_len, &g_brand_w, &g_brand_h);
    logmsg("brand mark: %s (%dx%d)", g_brand_tex ? "loaded" : "missing", g_brand_w, g_brand_h);
    if (audio_init() != 0) logmsg("audio: disabled (%s)", SDL_GetError());
    else {
        audio_set_muted(app.music_muted);
        logmsg("audio: soundtrack %s", app.music_muted ? "muted (R3 to unmute)" : "playing");
    }
    pad_open();
    logmsg("entering main loop");

    unsigned int last_status_ms = 0;
    unsigned int frames = 0;
    unsigned int start_ms = SDL_GetTicks();
    int diag_ready_sent = 0;
    last_status_ms = start_ms - 30000;
    int fade_screen = -1;
    double fade_t0 = 0.0;

    while (g_running) {
        Uint32 now = SDL_GetTicks();
        for (int b = 0; b < 16; b++) g_hits[b] = 0;
        pump_events();
        input_update(now);
        if (!app.ime_open && !app.search_open) handle_global_input();

        drain_slot(&g_job);
        drain_slot(&g_status_job);
        for (int ci = 0; ci < COVER_SLOTS; ci++) drain_slot(&g_cover_jobs[ci]);
        drain_slot(&g_jobs_job);
        drain_slot(&g_inst_job);
        drain_slot(&g_diag_job);

        /* queued pause/resume/cancel actions */
        core_run_ctl_queue();

        /* queued remove-from-PS5SX2 confirmation: run once the request slot is free */
        if (app.rm_queued && app.inst_confirm == 2 && !g_job) {
            app.rm_queued = 0;
            request_remove_installed(app.rm_id);
        }

        /* queued Cross-on-download press (drive already chosen): run before any
           poll grabs the request slot */
        if (app.start_dl_queued && !g_job) {
            app.start_dl_queued = 0;
            if (app.screen == SCR_DETAIL && app.d.valid && !job_active_now() &&
                (app.d.state != 2 || app.d.dlc_missing > 0))
                start_download_on_drive(app.drive_sel);
        }

        if (app.root_save_pending && !g_job) {
            app.root_save_pending = 0;
            char pth[256];
            snprintf(pth, sizeof pth, "%s", app.pending_root);
            app.pending_root[0] = 0;
            request_set_custom_root(pth);
        }

        /* a service version mismatch was stopped: bring the new payload up */
        if (app.svc_restart_pending && !g_job && (int)(now - app.svc_restart_at) >= 0) {
            app.svc_restart_pending = 0;
            app.last_svc_try = 0;
            last_status_ms = now - 30000;
            request_start_service();
        }

        /* service heartbeat */
        if (!g_status_job) {
            int upd_polling = app.upd_prompt_mode == 1 || !strcmp(app.upd_state, "checking") ||
                              !strcmp(app.upd_state, "downloading") || !strcmp(app.upd_state, "extracting");
            unsigned int interval = upd_polling ? 700u : (app.online ? 4000u : 2200u);
            if (now - last_status_ms > interval) {
                last_status_ms = now;
                request_status();
            }
        }
        /* one automatic diagnostic report shortly after the app has data, so
           user logs arrive without anyone pressing anything */
        if (app.online && app.cats_loaded && !diag_ready_sent) {
            diag_ready_sent = 1;
            request_diag_upload("app-ready");
        }
        /* service autostart when it is down (not while the updater is swapping it out).
           The gap grows with consecutive failed launches so a payload the loader
           accepts but the console cannot run is not resent every 6 s forever. */
        if (!g_job && app.online == 0 && app.status_fails >= 1 && !app.upd_apply_sent && !app.svc_restart_pending &&
            (app.last_svc_try == 0 || (unsigned int)(now - app.last_svc_try) >= svc_retry_gap_ms(app.svc_attempts))) {
            request_start_service();
        }

        /* check GitHub as soon as the service is online (on app open), and keep
           retrying while a check is failing so a flaky boot-time network never
           leaves the app silent about a new release */
        if (app.online && !g_job && !app.svc_restart_pending && !app.upd_apply_sent) {
            int due = 0;
            if (!app.upd_check_sent) due = 1;
            else if (!strcmp(app.upd_state, "error") && app.upd_retry_at && (int)(now - app.upd_retry_at) >= 0) due = 1;
            else if (!strcmp(app.upd_state, "checking") && app.upd_check_at &&
                     (unsigned int)(now - app.upd_check_at) > 120000u) due = 1;
            if (due && request_update_check()) {
                app.upd_check_sent = 1;
                app.upd_check_at = now;
                if (!strcmp(app.upd_state, "error")) {
                    if (app.upd_check_retries < 5) app.upd_check_retries++;
                    unsigned int delay = upd_retry_delay(app.upd_check_retries);
                    app.upd_retry_at = now + delay;
                    logmsg("update: retrying the update check in %us", delay / 1000u);
                } else {
                    app.upd_retry_at = 0;
                }
            }
        }

        /* categories: load once online, then refresh the counts every 20 s (and
           right after a download finishes, when consume_job resets cats_last_try) */
        if (app.online && !g_job) {
            int due;
            if (!app.cats_loaded) due = (app.cats_last_try == 0 || (unsigned int)(now - (unsigned int)app.cats_last_try) > 2000);
            else due = (app.cats_last_try != 0 && (unsigned int)(now - (unsigned int)app.cats_last_try) > 20000);
            if (due) {
                app.cats_last_try = now ? (int)now : 1;
                request_categories();
            }
        }

        /* detail */
        if (app.detail_need && app.screen == SCR_DETAIL && !app.detail_pending && !g_job) {
            int want = app.detail_need;
            app.detail_need = 0;
            request_detail_ex(want, 0);
        }

        /* catalogue paging */
        if (app.online && app.screen == SCR_CATALOG && app.cats_loaded && !g_job && !app.cat_pending) {
            if (app.gen_loaded != app.gen) {
                request_catalog(0, 0);
            } else if (app.n > 0 && app.n < app.total && app.n < MAX_ITEMS && !app.cat_done &&
                       app.sel >= app.n - PREFETCH_ITEMS) {
                request_catalog(app.n, 1);
            }
        }

        /* followed download job */
        if (app.online && app.job_id > 0 && !g_job) {
            unsigned int interval = job_active_now() ? 800u : 5000u;
            if (app.job_last_poll == 0 || (unsigned int)(now - app.job_last_poll) >= interval) request_job_poll();
        }

        /* downloads list */
        if (app.online && !app.dl_pending) {
            unsigned int interval = app.screen == SCR_DOWNLOADS ? 800u : ((app.ndl_active > 0 || job_active_now()) ? 1200u : 6000u);
            if (app.dl_last_poll == 0 || (unsigned int)(now - app.dl_last_poll) >= interval) request_jobs();
        }

        /* ---- user accepted the update: ask the service to download + stage it.
           If the state returns to "available" after the request (e.g. the POST
           landed while a periodic check was running) ask again - but at most
           once every 2.5 s. ---- */
        if (app.online && app.upd_consent && app.upd_prompt_mode == 1 &&
            !app.upd_install_pending && !g_job &&
            (!app.upd_install_sent || !strcmp(app.upd_state, "available")) &&
            strcmp(app.upd_state, "ready") != 0 &&
            strcmp(app.upd_state, "downloading") != 0 && strcmp(app.upd_state, "extracting") != 0 &&
            (app.upd_install_at == 0 || (unsigned int)(now - app.upd_install_at) >= 2500u)) {
            request_update_install();
        }

        /* ---- auto-update: install a staged release once the user confirmed and downloads are idle ---- */
        if (app.online && !g_job && !app.upd_apply_sent &&
            app.upd_consent && !strcmp(app.upd_state, "ready") &&
            app.jobs_active == 0 && app.ndl_active == 0 && !job_active_now() &&
            (app.upd_apply_last == 0 || (unsigned int)(now - app.upd_apply_last) >= 15000u)) {
            request_apply_update();
        }
        /* ---- the updater was sent but this app instance is still alive after 12s
           (the loader did not start it): send it again, up to twice ---- */
        if (app.online && !g_job && app.upd_apply_sent && app.upd_apply_at &&
            app.upd_apply_retries < 2 && (unsigned int)(now - app.upd_apply_at) >= 12000u) {
            app.upd_apply_retries++;
            app.upd_apply_sent = 0;
            app.upd_apply_last = 0;
            logmsg("update: the app is still open - sending the updater again (%d/2)", app.upd_apply_retries);
            request_apply_update();
        }

        /* autotest hook (/data/ps2store.conf autotest=<uid>) */
        core_autotest();
        if (app.autotest_started && app.screen == SCR_DETAIL && app.d.valid && app.d.state != 2 && !job_active_now() &&
            !g_job && app.job_id == 0) {
            send_start_download();
        }

        /* the drive picker belongs to the detail screen; close it if that screen
           is gone or the service dropped offline */
        if (app.drive_pick && (app.screen != SCR_DETAIL || !app.online || !app.d.valid)) app.drive_pick = 0;

        /* input (the update prompt is modal; the native keyboard owns the pad while it is up) */
        if (app.ime_open) {
            search_ime_poll();
        } else if (app.upd_prompt_open) {
            handle_update_prompt_input();
        } else if (app.search_open) handle_search_input();
        else if (app.drive_pick) handle_drive_picker_input();
        else if (app.screen == SCR_CATALOG) handle_catalog_input();
        else if (app.screen == SCR_DETAIL) handle_detail_input();
        else handle_downloads_input();

        update_cover_prefetch();

        draw_frame(&fade_t0, &fade_screen, now);
        if (!frames) logmsg("first frame presented (sdl error='%s')", SDL_GetError());
        frames++;
        SDL_Delay(16);
    }

    logmsg("shutting down");
    cover_clear_all();
    audio_shutdown();
    ui_shutdown();
    return 0;
}
