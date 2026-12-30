/*
 * ActionSTORE PS3 - link-only stub for libSceCommonDialog.
 *
 * The payload SDK ships no stub for libSceCommonDialog, and the system's
 * dialogs (the IME keyboard among them) refuse to start until
 * sceCommonDialogInitialize() has been called once per process. This file
 * defines the one symbol; build.sh turns it into build/stubs/libSceCommonDialog.so
 * (SONAME libSceCommonDialog.sprx) and hands it to ps5-native-tool with --stub,
 * which makes the title import the module like any other system library.
 * The console's loader binds the function by NID at start.
 *
 * One symbol only: every symbol here becomes an unconditional import, and a
 * name absent from the firmware's .sprx makes the loader reject the title.
 *
 *   sceCommonDialogInitialize  NID uoUpLGNkygk  (returns 0, or 0x80B80002
 *                               already-initialized - both count as ready)
 */
__asm__(".text\n"
        ".global sceCommonDialogInitialize\n"
        ".type sceCommonDialogInitialize, @function\n"
        "sceCommonDialogInitialize:\n"
        "  xor %eax, %eax\n"
        "  ret\n"
        ".size sceCommonDialogInitialize, . - sceCommonDialogInitialize\n");
