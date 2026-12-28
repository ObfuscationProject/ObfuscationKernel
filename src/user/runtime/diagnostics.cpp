// Diagnostics output: every runtime line goes to the console through this
// unit. Since WP7a several CPUs emit at once without the kernel lock, so each
// CPU stages its text and the console takes it a whole line at a time.
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
extern "C" void ok_platform_console_write_char(char) __attribute__((weak));

namespace
{
constinit smp::RankedSpinLock<smp::LockRank::console> console_lock{}; // One text out whole, from any CPU.
char console_last{'\n'};

// A diagnostic line is built from several emits, and since WP7a CPUs build
// theirs at once without the kernel lock: each CPU stages its text and the
// console takes it a whole line at a time (through the last newline), so
// lines of different CPUs never interleave. Text that ends no line waits for
// the CPU's next newline, its next step's end or the report (flush_emit).
struct alignas(64) EmitStage
{
    std::array<char, 1024> bytes{};
    usize size{};
    bool line_start{}; // The staged text opens a line (emit_line).
};

constinit std::array<EmitStage, smp::max_cpus> emit_stages{};

void write_console(std::string_view text, bool line)
{
    for (const auto part : {std::string_view{line && console_last != '\n' ? "\n" : ""}, text})
    {
        for (char c : part)
        {
            if (console_last = c; ok_platform_console_write_char != nullptr)
            {
                ok_platform_console_write_char(c);
            }
        }
    }
}

// Writes the first `count` staged bytes as one console hold.
void flush_stage(EmitStage& stage, usize count)
{
    {
        const decltype(console_lock)::Guard guard(console_lock);
        write_console({stage.bytes.data(), count}, stage.line_start);
    }
    for (usize i = count; i < stage.size; ++i)
    {
        stage.bytes[i - count] = stage.bytes[i];
    }
    stage.size -= count;
    stage.line_start = false;
}

void emit_text(std::string_view text, bool line)
{
    const auto cpu = smp::current_cpu();
    if (cpu >= smp::max_cpus)
    {
        const decltype(console_lock)::Guard guard(console_lock);
        write_console(text, line);
        return;
    }
    auto& stage = emit_stages[cpu];
    if (line)
    {
        if (stage.size == stage.bytes.size())
        {
            flush_stage(stage, stage.size);
        }
        if (!stage.size)
        {
            stage.line_start = true;
        }
        else if (stage.bytes[stage.size - 1] != '\n')
        {
            stage.bytes[stage.size++] = '\n';
        }
    }
    for (char c : text)
    {
        if (stage.size == stage.bytes.size())
        {
            flush_stage(stage, stage.size);
        }
        stage.bytes[stage.size++] = c;
    }
    usize last = stage.size;
    while (last && stage.bytes[last - 1] != '\n')
    {
        --last;
    }
    if (last)
    {
        flush_stage(stage, last);
    }
}
} // namespace

// This CPU's staged text that ends no line yet.
void flush_emit()
{
    const auto cpu = smp::current_cpu();
    if (cpu < smp::max_cpus && emit_stages[cpu].size)
    {
        flush_stage(emit_stages[cpu], emit_stages[cpu].size);
    }
}

void emit(std::string_view text)
{
    emit_text(text, false);
}

void emit_line(std::string_view text)
{
    emit_text(text, true);
}

void emit_number(u64 value)
{
    char digits[20];
    usize first = sizeof digits;
    do
    {
        digits[--first] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    emit({&digits[first], sizeof digits - first});
}

[[maybe_unused]] void emit_hex(u64 value)
{
    char digits[18] = {'0', 'x'};
    for (usize i = 0; i < 16; ++i)
    {
        digits[i + 2] = "0123456789abcdef"[(value >> ((15 - i) * 4)) & 15];
    }
    emit({digits, 18});
}

bool emit_entry_stack_stats()
{
    const auto stats = entry_stacks.accounting();
    if (!stats.backing_bytes)
    {
        return false; // Early scheduler diagnostics precede arena activation.
    }
    static memory::KernelEntryStackAccounting previous{};
    static bool emitted{};
    if (emitted && stats.reservations == previous.reservations && stats.releases == previous.releases
        && stats.activations == previous.activations && stats.quarantined_slots == previous.quarantined_slots
        && stats.active_slots == previous.active_slots)
    {
        return false;
    }
    previous = stats;
    emitted = true;
    emit("\nOK_ENTRY_STACKS version=1 scope=actual-user cpu=0 capacity=");
    emit_number(memory::KernelEntryStackPool::capacity);
    emit(" usable_bytes=");
    emit_number(memory::KernelEntryStackPool::usable_bytes);
    emit(" backing_bytes=");
    emit_number(stats.backing_bytes);
    emit(" leased=");
    emit_number(stats.leased_slots);
    emit(" active=");
    emit_number(stats.active_slots);
    emit(" quarantine=");
    emit_number(stats.quarantined_slots);
    emit(" peak=");
    emit_number(stats.peak_slots);
    emit(" reservations=");
    emit_number(stats.reservations);
    emit(" releases=");
    emit_number(stats.releases);
    emit(" activations=");
    emit_number(stats.activations);
    emit(" syscalls=");
    emit_number(entry_total(&EntryCpu::syscalls));
    emit(" timers=");
    emit_number(entry_total(&EntryCpu::timers));
    emit(" faults=");
    emit_number(entry_total(&EntryCpu::faults));
    emit(" rejected=");
    emit_number(entry_total(&EntryCpu::rejections));
    emit(" guards=mapped-canaries smp=0\n");
    report_interrupts();
    return true;
}
} // namespace runtime_detail
} // namespace ok::user::native
