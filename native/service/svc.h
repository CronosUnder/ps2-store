// ActionSTORE PS2 console service (ps2d) - shared declarations.
// Serves the PS2 catalogue to the SDL app and downloads disc images
// straight into the PS5SX2 emulator's games folder.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifndef SVC_PORT
#define SVC_PORT 34283
#endif
#ifndef DATA_ROOT
#define DATA_ROOT "/data/ps2store"
#endif
#ifndef CATALOG_FILE
#define CATALOG_FILE DATA_ROOT "/catalog.jsonl"
#endif
#ifndef APP0_CATALOG
#define APP0_CATALOG "/app0/catalog.jsonl"
#endif
/* The elfldr-spawned service may not see the app's /app0 mount; the package
   folder on the data partition is always there. */
#ifndef HOMEBREW_CATALOG
#define HOMEBREW_CATALOG "/data/homebrew/PPSA99421/catalog.jsonl"
#endif
#ifndef COVERS_DIR
#define COVERS_DIR DATA_ROOT "/covers"
#endif
#ifndef TMP_DIR
#define TMP_DIR DATA_ROOT "/tmp"
#endif
#ifndef UPDATE_DIR
#define UPDATE_DIR DATA_ROOT "/update"
#endif
#ifndef LOG_FILE
#define LOG_FILE DATA_ROOT "/service.log"
#endif

void slog(const char* fmt, ...);
void mkdir_p(const char* path);
void safe_filename(const char* in, char* out, size_t cap);
void url_encode(const char* in, char* out, size_t cap);
void url_decode(const char* in, char* out, size_t cap);
int ends_ci(const char* s, const char* suf);
int contains_ci(const char* hay, const char* needle);
void json_escape(const char* in, char* out, size_t cap);
long long now_ms(void);
