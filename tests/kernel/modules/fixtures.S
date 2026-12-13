/* The fixture module images for the in-guest loader check (debug builds).
 * xmake builds them before this file is assembled (OK_MODULE_FIXTURE_*). */
    .section .rodata.ok_module_fixtures,"a"
    .balign 16
    .globl ok_module_fixture_provider_begin
ok_module_fixture_provider_begin:
    .incbin OK_MODULE_FIXTURE_PROVIDER
    .globl ok_module_fixture_provider_end
ok_module_fixture_provider_end:
    .balign 16
    .globl ok_module_fixture_consumer_begin
ok_module_fixture_consumer_begin:
    .incbin OK_MODULE_FIXTURE_CONSUMER
    .globl ok_module_fixture_consumer_end
ok_module_fixture_consumer_end:
