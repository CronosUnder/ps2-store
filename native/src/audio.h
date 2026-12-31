#pragma once

/* Procedural, original chill lo-fi soundtrack (no external audio file,
   no copyrighted material). Starts when the app opens and loops continuously. */
int  audio_init(void);
void audio_shutdown(void);
int  audio_ok(void);
int  audio_muted(void);
void audio_set_muted(int m);
void audio_toggle(void);
