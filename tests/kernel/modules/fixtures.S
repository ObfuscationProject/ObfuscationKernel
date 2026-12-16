/* The fixture module images for the in-guest loader check (debug builds).
 * xmake builds them and writes OK_MODULE_FIXTURE_INCLUDE before this file is
 * assembled; that file names each image's SHA-256, so a changed image changes
 * the preprocessed source (compiler caches do not see .incbin inputs). */
    .section .rodata.ok_module_fixtures,"a"
#include OK_MODULE_FIXTURE_INCLUDE
