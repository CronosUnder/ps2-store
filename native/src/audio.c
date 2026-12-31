// ActionSTORE PS2 - original chill lo-fi soundtrack.
//
// Everything here is synthesised from scratch in the audio callback: a mellow
// 82 BPM lo-fi hip-hop loop in F major (Fmaj7 - Em7 - Dm7 - Cmaj7) with
// swung 16ths, warm Rhodes-style electric piano chords, a soft sine bass, a
// dusty boom-bap kick / brushed snare / crisp hats, a sparse pentatonic bell
// melody through a dotted-8th ping-pong delay and a slow sine pad. Gentle
// saturation, low peak level.
// Note (v0.3.0): the old vinyl hiss + tick layer read as constant static on
// the console speakers, and the 9 kHz master low-pass made the track sound
// muffled - both are gone; the master is open up to ~16 kHz now.
// Made to sit in the background for hours without fatigue. No samples, no
// external files, nothing copyrighted.
#include "audio.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifndef AUDIO_TEST
#include <SDL2/SDL.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define TWO_PI (2.0 * M_PI)
#define SONG_BPM 82.0
#define SWING 0.62 /* share of the beat taken by the first 8th (light shuffle) */

typedef struct {
    double sr;
    uint64_t frame;
    uint32_t rng;
    float lp_l, lp_r;      /* master low-pass (soft top end) */
    float hat_lp;          /* one-pole low-pass used to build the hat high-pass */
    float snare_lp;        /* noise body low-pass for the snare */
    float* dl;             /* ping-pong delay lines */
    float* dr;
    int dlen, dpos;
    float dcx_l, dcy_l, dcx_r, dcy_r;
} music_t;

static music_t g_m;
static int g_music_ready;

/* ---- harmony (MIDI note numbers) ---------------------------------------- */
static const int CHORD[4][4] = {
    {53, 57, 60, 64}, /* Fmaj7 : F3 A3 C4 E4  */
    {52, 55, 59, 62}, /* Em7   : E3 G3 B3 D4  */
    {50, 53, 57, 60}, /* Dm7   : D3 F3 A3 C4  */
    {48, 52, 55, 59}, /* Cmaj7 : C3 E3 G3 B3  */
};
/* soft sine bass root per chord */
static const int BASS_ROOT[4] = {41, 40, 38, 36}; /* F2 E2 D2 C2 */

/* sparse bell melody on the 8th-note grid (8 slots per bar, 0 = rest).
   F major pentatonic: F G A C D. Two phrases with a lot of air between notes. */
static const int MELODY[16][8] = {
    {0, 0, 0, 0, 0, 0, 0, 0},      /* bar 1   Fmaj7 */
    {0, 0, 0, 0, 0, 0, 0, 0},      /* bar 2   Fmaj7 */
    {0, 0, 0, 0, 0, 0, 72, 0},     /* bar 3   Em7   C5 */
    {0, 0, 74, 0, 72, 0, 0, 0},    /* bar 4   Em7   D5 . C5 */
    {0, 0, 0, 0, 0, 69, 0, 0},     /* bar 5   Dm7   A4 */
    {0, 0, 67, 0, 69, 0, 0, 0},    /* bar 6   Dm7   G4 . A4 */
    {0, 0, 0, 0, 72, 0, 0, 0},     /* bar 7   Cmaj7 C5 */
    {0, 0, 0, 0, 0, 0, 0, 0},      /* bar 8   Cmaj7 */
    {0, 0, 0, 0, 0, 0, 77, 0},     /* bar 9   Fmaj7 F5 */
    {0, 0, 74, 0, 72, 0, 0, 0},    /* bar 10  Fmaj7 D5 . C5 */
    {0, 0, 0, 0, 69, 0, 72, 0},    /* bar 11  Em7   A4 . C5 */
    {0, 0, 0, 0, 0, 0, 0, 0},      /* bar 12  Em7 */
    {0, 0, 69, 0, 0, 72, 0, 0},    /* bar 13  Dm7   A4 . C5 */
    {0, 0, 0, 74, 0, 72, 0, 0},    /* bar 14  Dm7   D5 . C5 */
    {0, 0, 67, 0, 69, 0, 0, 0},    /* bar 15  Cmaj7 G4 . A4 */
    {0, 0, 0, 0, 0, 0, 0, 0},      /* bar 16  Cmaj7 */
};

static inline double midi_hz(int m) { return 440.0 * pow(2.0, (double)(m - 69) / 12.0); }
static inline double frac(double x) { return x - floor(x); }

static inline float rng_f(uint32_t* s) {
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    /* >> 9 leaves 23 unsigned bits (0..8388607); subtract the midpoint so the
       result is actually -1..1. Without the -1 it was 0..2: every noise term
       got a +1 DC bias and the vinyl "tick" test (noise > 0.9985) fired on
       half of all samples - a 0.09 square hiss at up to Nyquist. */
    return (float)((int32_t)(*s >> 9)) / 4194304.0f - 1.0f;
}

/* warm electric-piano-ish tone: fundamental + a little 2nd harmonic */
static inline double ep_tone(double x) {
    double s = sin(x);
    return s + 0.16 * s * cos(x);
}

/* brighter Rhodes voice for the comping chords (more harmonics so the
   harmony reads clearly over the bass and does not sound muffled) */
static inline double ep_chord(double x) {
    double s = sin(x);
    return s + 0.30 * s * cos(x) + 0.06 * sin(3.0 * x) + 0.035 * sin(4.0 * x);
}

static int music_init(music_t* m, double sr) {
    memset(m, 0, sizeof *m);
    m->sr = sr > 8000.0 ? sr : 44100.0;
    m->rng = 0x9E3779B9u;
    /* dotted-8th ping-pong delay for the melody */
    double beat = 60.0 / SONG_BPM;
    m->dlen = (int)(m->sr * beat * 0.75) + 1;
    if (m->dlen < 64) m->dlen = 64;
    m->dl = (float*)calloc((size_t)m->dlen, sizeof(float));
    m->dr = (float*)calloc((size_t)m->dlen, sizeof(float));
    if (!m->dl || !m->dr) {
        free(m->dl);
        free(m->dr);
        m->dl = m->dr = NULL;
        return -1;
    }
    m->dpos = 0;
    return 0;
}

static void music_render(music_t* m, int16_t* out, int frames) {
    const double sr = m->sr;
    const double beat = 60.0 / SONG_BPM;
    const double bar = beat * 4.0;
    const double lp_a = 1.0 - exp(-TWO_PI * 16500.0 / sr);  /* master low-pass: open, not muffled */
    const double hat_a = 1.0 - exp(-TWO_PI * 6000.0 / sr);  /* hat high-pass split */
    const double san_a = 1.0 - exp(-TWO_PI * 1400.0 / sr);  /* snare noise body */
    const int dlen = m->dlen > 0 ? m->dlen : 1;

    for (int i = 0; i < frames; i++) {
        double t = (double)m->frame / sr;
        double beat_pos = t / beat;
        double bar_pos = beat_pos / 4.0;
        int song_bar = (int)floor(bar_pos);
        if (song_bar < 0) song_bar = 0;
        song_bar &= 15;
        int chord = (song_bar >> 1) & 3;
        int odd_bar = song_bar & 1;
        double bar_t = frac(bar_pos) * bar;        /* seconds into the bar */
        double beat_in_bar = frac(bar_pos) * 4.0;  /* 0..4 */
        double bp = frac(beat_pos);                /* 0..1 inside the beat */
        double tb = bp * beat;                     /* seconds since the beat */
        int beat_i = (int)beat_in_bar;             /* 0..3 */

        /* swung 16th grid: the odd 16ths sit late, on the shuffled 8th */
        int sib;          /* 16th index inside the beat (0..3) */
        double step_dur;
        double ts16;      /* seconds since this 16th started */
        if (bp < SWING) {
            double lp = bp / SWING;
            sib = lp < 0.5 ? 0 : 1;
            step_dur = SWING * beat * 0.5;
            ts16 = frac(lp * 2.0) * step_dur;
        } else {
            double lp = (bp - SWING) / (1.0 - SWING);
            sib = lp < 0.5 ? 2 : 3;
            step_dur = (1.0 - SWING) * beat * 0.5;
            ts16 = frac(lp * 2.0) * step_dur;
        }
        (void)step_dur;

        double relb = (bar - bar_t) < 0.14 ? (bar - bar_t) / 0.14 : 1.0; /* bar-end fade */
        if (relb < 0.0) relb = 0.0;

        float noise = rng_f(&m->rng);
        float dry = 0.0f; /* melody send into the delay */

        /* sidechain: bass and chords breathe a little under the kick */
        double duck = 1.0 - 0.22 * exp(-tb * 14.0);

        /* ---- Rhodes-style electric piano: two soft comping strikes a bar --- */
        double ep_l = 0.0, ep_r = 0.0;
        {
            double ts1 = bar_t;
            double e1 = (1.0 - exp(-ts1 * 55.0)) * exp(-ts1 * 1.15) * relb;
            double ts2 = bar_t - 2.5 * beat; /* the swung "and" of 2 */
            double e2 = 0.0;
            if (ts2 > 0.0) e2 = (1.0 - exp(-ts2 * 65.0)) * exp(-ts2 * 1.55) * relb * 0.72;
            double trem = 1.0 + 0.08 * sin(TWO_PI * 3.9 * t);
            double cenv = duck * trem;
            if (e1 > 1e-4) {
                for (int v = 0; v < 4; v++) {
                    double f = midi_hz(CHORD[chord][v]);
                    double x = TWO_PI * f * ts1;
                    double w = ep_chord(x) * e1;
                    double pan = -0.55 + (double)v * 0.37;
                    ep_l += w * (0.5 - 0.22 * pan);
                    ep_r += w * (0.5 + 0.22 * pan);
                }
            }
            if (e2 > 1e-4) {
                for (int v = 0; v < 4; v++) {
                    double f = midi_hz(CHORD[chord][v]);
                    double x = TWO_PI * f * ts2;
                    double w = ep_chord(x) * e2;
                    double pan = -0.55 + (double)v * 0.37;
                    ep_l += w * (0.5 - 0.22 * pan);
                    ep_r += w * (0.5 + 0.22 * pan);
                }
            }
            ep_l *= 0.125 * cenv;
            ep_r *= 0.125 * cenv;
        }

        /* ---- slow sine pad: glues the chords together ------------------------ */
        double pad_l = 0.0, pad_r = 0.0;
        {
            double patt = bar_t / 0.7;
            double prel = (bar - bar_t) / 0.7;
            if (patt > 1.0) patt = 1.0;
            if (prel > 1.0) prel = 1.0;
            double penv = patt * prel;
            if (penv > 1e-4) {
                for (int v = 0; v < 4; v++) {
                    double f = midi_hz(CHORD[chord][v]);
                    double w = sin(TWO_PI * f * t + (double)v * 0.9) * penv;
                    double pan = -0.7 + (double)v * 0.45;
                    pad_l += w * (0.5 - 0.28 * pan);
                    pad_r += w * (0.5 + 0.28 * pan);
                }
                pad_l *= 0.034;
                pad_r *= 0.034;
            }
        }

        /* ---- soft sine bass: root on the 1, pickup on the swung "and" ------- */
        double bass = 0.0;
        {
            int root = BASS_ROOT[chord];
            double t1 = bar_t;
            double b1 = (1.0 - exp(-t1 * 130.0)) * exp(-t1 * 1.75) * relb;
            double x = TWO_PI * midi_hz(root) * t1;
            bass += ep_tone(x) * b1;
            double t2 = bar_t - 2.5 * beat;
            if (t2 > 0.0) {
                double b2 = (1.0 - exp(-t2 * 150.0)) * exp(-t2 * 2.8) * relb * 0.85;
                bass += ep_tone(TWO_PI * midi_hz(root) * t2) * b2;
            }
            double t3 = bar_t - 3.5 * beat;
            if (t3 > 0.0 && odd_bar) {
                double b3 = (1.0 - exp(-t3 * 150.0)) * exp(-t3 * 3.2) * relb * 0.55;
                bass += ep_tone(TWO_PI * midi_hz(root + 7) * t3) * b3;
            }
            bass *= 0.155 * (0.55 + 0.45 * duck);
        }

        /* ---- sparse bell melody on the swung 8ths --------------------------- */
        {
            int slot = beat_i * 2 + (sib >= 2 ? 1 : 0);
            double t8 = sib < 2 ? bp * beat : (bp - SWING) * beat;
            int note = MELODY[song_bar][slot];
            if (note > 0 && t8 >= 0.0) {
                double f = midi_hz(note);
                double aenv = 1.0 - exp(-t8 * 90.0);
                double denv = exp(-t8 * 2.5);
                double vib = 1.0 + 0.0022 * sin(TWO_PI * 4.6 * t);
                double x = TWO_PI * f * t8 * vib;
                double s = sin(x);
                double w = (s + 0.30 * sin(2.0 * x) + 0.12 * sin(3.0 * x) + 0.05 * sin(4.0 * x)) * aenv * denv;
                double v = w * 0.150;
                pad_l += v * 0.55;
                pad_r += v * 0.55;
                dry += (float)(v * 0.95);
            }
        }

        /* ---- dusty drums ---------------------------------------------------- */
        double dr_l = 0.0, dr_r = 0.0;
        {
            /* kick on 1 and 3 (soft low sweep) + ghost after the "and" of 3 */
            if (beat_i == 0 || beat_i == 2) {
                if (tb < 0.42) {
                    double kenv = exp(-tb * 13.0) * (1.0 - exp(-tb * 140.0));
                    double kph = TWO_PI * (47.0 * tb + (72.0 / 26.0) * (1.0 - exp(-tb * 26.0)));
                    double k = sin(kph) * kenv * 0.34;
                    dr_l += k;
                    dr_r += k;
                }
            }
            if (beat_i == 3 && sib == 2 && ts16 < 0.3) {
                double genv = exp(-ts16 * 17.0) * (1.0 - exp(-ts16 * 130.0));
                double gph = TWO_PI * (48.0 * ts16 + (60.0 / 26.0) * (1.0 - exp(-ts16 * 26.0)));
                double g = sin(gph) * genv * 0.20;
                dr_l += g;
                dr_r += g;
            }
            /* brushed snare on beats 2 and 4 */
            if ((beat_i == 1 || beat_i == 3) && tb < 0.34) {
                double senv = exp(-tb * 20.0) * (1.0 - exp(-tb * 620.0));
                m->snare_lp += (float)san_a * (noise - m->snare_lp);
                double tone = sin(TWO_PI * (172.0 - 18.0 * tb) * tb) * exp(-tb * 32.0);
                double sn = m->snare_lp * senv * 0.30 + tone * 0.085;
                dr_l += sn;
                dr_r += sn * 0.94;
            }
            /* quiet closed hats on the swung 8ths + a few 16th ghosts */
            {
                int eight = (sib == 0 || sib == 2);
                int ghost = (sib == 1 || sib == 3);
                if (eight && ts16 < 0.14) {
                    m->hat_lp += (float)hat_a * (noise - m->hat_lp);
                    double hp = (double)(noise - m->hat_lp);
                    double accent = (sib == 2) ? 0.105 : 0.072;
                    double h = hp * exp(-ts16 * 62.0) * accent;
                    dr_l += h * 0.82;
                    dr_r += h;
                } else if (ghost && song_bar >= 4 && ts16 < 0.07) {
                    m->hat_lp += (float)hat_a * (noise - m->hat_lp);
                    double hp = (double)(noise - m->hat_lp);
                    double h = hp * exp(-ts16 * 110.0) * 0.038;
                    dr_l += h;
                    dr_r += h * 0.8;
                }
                /* soft open hat lift on the swung "and" of 4, every other bar */
                if (sib == 2 && beat_i == 3 && odd_bar && ts16 < 0.3) {
                    m->hat_lp += (float)hat_a * (noise - m->hat_lp);
                    double hp = (double)(noise - m->hat_lp);
                    double h = hp * exp(-ts16 * 11.0) * 0.060;
                    dr_l += h * 0.7;
                    dr_r += h;
                }
            }
        }

        /* ---- (v0.3.0) no vinyl hiss / crackle layer: it was heard as constant
           static on the console speakers. The noise generator is now only used
           for the drums (snare brush + hats). --------------------------------- */

        /* ---- dotted-8th ping-pong delay on the melody send ------------------ */
        float el = m->dl[m->dpos];
        float er = m->dr[m->dpos];
        m->dl[m->dpos] = dry * 0.85f + er * 0.36f;
        m->dr[m->dpos] = el * 0.82f;
        if (++m->dpos >= dlen) m->dpos = 0;
        double echo_l = el * 0.30;
        double echo_r = er * 0.30;

        double l = ep_l + pad_l + bass + dr_l + echo_l;
        double r = ep_r + pad_r + bass + dr_r + echo_r;

        /* warm master low-pass (one-pole on each side) */
        m->lp_l += (float)lp_a * ((float)l - m->lp_l);
        m->lp_r += (float)lp_a * ((float)r - m->lp_r);
        l = m->lp_l;
        r = m->lp_r;

        /* very gentle saturation; keeps the top soft and the level modest */
        double fade = t < 0.8 ? t / 0.8 : 1.0;
        l = tanhf((float)(l * 1.38)) * 0.84 * fade;
        r = tanhf((float)(r * 1.38)) * 0.84 * fade;

        /* DC blocker */
        {
            double yl = l - m->dcx_l + 0.995 * m->dcy_l;
            double yr = r - m->dcx_r + 0.995 * m->dcy_r;
            m->dcx_l = l; m->dcy_l = yl;
            m->dcx_r = r; m->dcy_r = yr;
            l = yl; r = yr;
        }

        if (l > 0.98) l = 0.98;
        if (l < -0.98) l = -0.98;
        if (r > 0.98) r = 0.98;
        if (r < -0.98) r = -0.98;
        out[i * 2] = (int16_t)(l * 32767.0);
        out[i * 2 + 1] = (int16_t)(r * 32767.0);
        m->frame++;
    }
}

#ifndef AUDIO_TEST
static SDL_AudioDeviceID g_dev;
static volatile int g_muted;

static void SDLCALL audio_callback(void* ud, Uint8* stream, int len) {
    (void)ud;
    int frames = len / (int)(sizeof(int16_t) * 2);
    if (frames > 0 && g_music_ready && !g_muted) music_render(&g_m, (int16_t*)stream, frames);
    else if (len > 0) memset(stream, 0, (size_t)len);
}

int audio_muted(void) { return g_muted; }
void audio_set_muted(int m) { g_muted = m ? 1 : 0; }
void audio_toggle(void) { g_muted = !g_muted; }

int audio_init(void) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        g_music_ready = 0;
        return -1;
    }
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof want);
    memset(&have, 0, sizeof have);
    want.freq = 44100;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_callback;
    want.userdata = NULL;
    g_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
    if (!g_dev) {
        g_music_ready = 0;
        return -1;
    }
    if (have.format != AUDIO_S16SYS || have.channels != 2) {
        /* the synth writes interleaved 16-bit stereo only */
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
        g_music_ready = 0;
        return -1;
    }
    if (music_init(&g_m, have.freq ? (double)have.freq : 44100.0) != 0) {
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
        g_music_ready = 0;
        return -1;
    }
    g_music_ready = 1;
    SDL_PauseAudioDevice(g_dev, 0);
    return 0;
}

void audio_shutdown(void) {
    if (g_dev) {
        SDL_PauseAudioDevice(g_dev, 1);
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
    }
    g_music_ready = 0;
    free(g_m.dl);
    free(g_m.dr);
    g_m.dl = g_m.dr = NULL;
}

int audio_ok(void) { return g_music_ready; }
#endif
