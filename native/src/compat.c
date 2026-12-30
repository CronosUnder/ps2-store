// Small libc gaps between what the static SDL2 build expects and what the
// clean-room libc.prx + SDK stubs export on this title toolchain.
//
//  * libiconv: SDL_iconv.c calls these on the libiconv build of SDL2. The app
//    never converts text between encodings (UTF-8 end to end), so a pass-through
//    that copies bytes is enough. Linking our own keeps libiconv.a (and with it
//    nl_langinfo / ___mb_cur_max) out of the binary.
#include <stddef.h>
#include <string.h>

void* libiconv_open(const char* tocode, const char* fromcode) {
    (void)tocode;
    (void)fromcode;
    return (void*)1;
}

int libiconv_close(void* cd) {
    (void)cd;
    return 0;
}

size_t libiconv(void* cd, char** inbuf, size_t* inbytesleft, char** outbuf, size_t* outbytesleft) {
    (void)cd;
    if (!inbuf || !*inbuf) return 0; /* reset request */
    size_t n = *inbytesleft < *outbytesleft ? *inbytesleft : *outbytesleft;
    if (n) {
        memcpy(*outbuf, *inbuf, n);
        *inbuf += n;
        *inbytesleft -= n;
        *outbuf += n;
        *outbytesleft -= n;
    }
    return *inbytesleft ? (size_t)-1 : 0;
}


// SDL's PS5 video backend opens a physical USB keyboard during video init.
// A title's sceKeyboardInit crashes on a console (libSceKeyboard is not one of
// a title's modules), so these stand-ins report "no keyboard" instead; the
// controller is the input this title reads anyway. The IME dialog
// (libSceImeDialog) is NOT stubbed here any more - the search box opens the
// system keyboard through it (see the IME section in input.c, and the --wrap
// guards in build.sh).
int sceKeyboardInit(void) { return 0; }
int sceKeyboardOpen(int a, int b, int c, void* d) { (void)a; (void)b; (void)c; (void)d; return -1; }
int sceKeyboardReadState(int h, void* s) { (void)h; (void)s; return -1; }
int sceKeyboardClose(int h) { (void)h; return 0; }