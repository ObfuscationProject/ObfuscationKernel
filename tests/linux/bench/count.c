// QEMU 8.2 plugin ABI v1, one x86_64 TCG CPU. The distro binary exports the
// callbacks but does not install headers. Only opaque handles cross this ABI.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct block;
struct instruction;
typedef void (*translate_fn)(uint64_t, struct block*);
typedef void (*execute_fn)(unsigned, void*);
extern void qemu_plugin_register_vcpu_tb_trans_cb(uint64_t, translate_fn);
extern size_t qemu_plugin_tb_n_insns(const struct block*);
extern struct instruction* qemu_plugin_tb_get_insn(const struct block*, size_t);
extern uint64_t qemu_plugin_insn_vaddr(const struct instruction*);
extern size_t qemu_plugin_insn_size(const struct instruction*);
extern const void* qemu_plugin_insn_data(const struct instruction*);
extern void qemu_plugin_register_vcpu_insn_exec_cb(struct instruction*, execute_fn, int, void*);

int qemu_plugin_version = 1;
static FILE *totals, *profile;
static int active;
static uint64_t count;
static unsigned test, batch;

// Profiling is optional. Keep a sparse list to clear only the PCs hit in
// this batch. The total includes user mode and code outside the image too.
#define BASE UINT64_C(0xffffffff80100000)

enum
{
    extent = 16 << 20
};

static unsigned hits[extent], touched[extent], used;

static void instruction(unsigned cpu, void* data)
{
    (void)cpu;
    if (active)
    {
        ++count;
        uintptr_t offset = (uintptr_t)data - BASE;
        if (profile && offset < extent && !hits[offset]++)
        {
            touched[used++] = offset;
        }
    }
}

static void marker(unsigned cpu, void* data)
{
    (void)cpu;
    switch ((uintptr_t)data)
    {
        case 1:
            count = 0;
            active = 1;
            break;
        case 2:
            active = 0;
            fprintf(totals, "%llu\n", (unsigned long long)count);
            while (used)
            {
                unsigned offset = touched[--used];
                fprintf(profile, "%u %u %llx %u\n", test, batch, (unsigned long long)(BASE + offset), hits[offset]);
                hits[offset] = 0;
            }
            ++batch;
            fflush(NULL);
            break;
        case 3:
            ++test;
            batch = 0;
            fputs("case\n", totals);
            fflush(totals);
            break;
    }
}

static void translate(uint64_t id, struct block* block)
{
    (void)id;
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(block); ++i)
    {
        struct instruction* insn = qemu_plugin_tb_get_insn(block, i);
        uintptr_t pc = qemu_plugin_insn_vaddr(insn);
        if (pc >= 0x40000000 && pc < 0x40100000 && qemu_plugin_insn_size(insn) == 8)
        {
            const unsigned char* code = qemu_plugin_insn_data(insn);
            if (!memcmp(code, "\x0f\x1f\x84\0OKB", 7) && code[7] >= 1 && code[7] <= 3)
            {
                qemu_plugin_register_vcpu_insn_exec_cb(insn, marker, 0, (void*)(uintptr_t)code[7]);
                continue;
            }
        }
        qemu_plugin_register_vcpu_insn_exec_cb(insn, instruction, 0, (void*)pc);
    }
}

int qemu_plugin_install(uint64_t id, const void* info, int argc, char** argv)
{
    (void)info;
    if (argc != 1 || strncmp(argv[0], "out=", 4) || !(totals = fopen(argv[0] + 4, "w")))
    {
        return -1;
    }
    if (!strcmp(argv[0] + 4, "ok.counts") && !(profile = fopen("ok.pcs", "w")))
    {
        return -1;
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, translate);
    return 0;
}
