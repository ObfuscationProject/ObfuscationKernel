#pragma once

#include "ok/arch/clock.hpp"
#include "ok/interrupt/irq_chip.hpp"
#include "ok/sched/wait_registration.hpp"
#include "ok/smp/gate.hpp"
#include "ok/time/latency_histogram.hpp"

#include <type_traits>

namespace ok::display
{
class InputDevice;
} // namespace ok::display

namespace ok::interrupt
{

// Platform interrupt service over the profile's PlatformIrqChip. Top halves
// arrive from the architecture trap paths of the CPU a line is routed to,
// with interrupts disabled. Any draining CPU can run bottom halves. CPU 0's
// loop holds the kernel lock during boot and forced BKL dispatch and drops
// it for the normal native runtime drain. The router serializes one line's
// handlers. Drivers must synchronize with other lines, submissions and reset.
// The boot CPU consumes the event sources and idles in idle_until_interrupt()
// when nothing is runnable. Every call is made with interrupts disabled.
//
// Routing: on a controller that can target CPUs (GICv2 on aarch64, the PLIC
// on rv64, the I/O APIC on x86_64) a line bound while N CPUs are online goes
// to the (line mod N)-th online CPU in logical order; others deliver to CPU 0
// (the 8259 pairs, including x86_64's fallback when the MADT describes no I/O
// APIC, and the uniprocessor profiles). A top half that wakes exactly one
// remote device waiter moves its line to that CPU, unless
// retarget_platform_irq() pinned the line.
struct IrqStatistics
{
    usize waits{0};
    usize ticks{0};
    usize delivered{0};
    usize serviced{0};
    usize spurious{0};
    usize controller_errors{0};
};

// Initializes the controller once and lets the platform bind its own devices.
Status start_platform_irqs();
[[nodiscard]] bool platform_irqs_started();
// True when this profile has a controller driver and can idle on interrupts.
[[nodiscard]] bool platform_irqs_supported();
#if !defined(OK_NATIVE_MODULE_BUILD)
Status bind_platform_irq(IrqLine line, IrqTrigger trigger, IrqHandler handler, void* context);
Status unbind_platform_irq(IrqLine line, IrqHandler handler, void* context);
#endif
class Ps2Irqs;
class InputIrq;

struct InputArm
{
    using Lock = smp::RankedSpinLock<smp::LockRank::device>;
    Lock& lock;
    void (&enable)(InputIrq&);
    void (&harvest)(InputIrq&);
};

Status bind_input_irq(InputIrq& binding, IrqLine line, IrqTrigger trigger, InputArm arm);
Status unbind_input_irq(InputIrq& binding);

struct InputCount
{
    usize added{}, auxiliary{};
};

// The callback reports only new records staged for this device's poll().
class InputIrq final
{
public:
    using Handler = InputCount (*)(InputIrq&);

    constexpr InputIrq(display::InputDevice& device, Handler handler)
        : device_(device)
        , handler_(handler)
    {
    }

    InputIrq(const InputIrq&) = delete;
    InputIrq& operator=(const InputIrq&) = delete;

    display::InputDevice& device() const
    {
        return device_;
    }

private:
    friend Status bind_input_irq(InputIrq&, IrqLine, IrqTrigger, InputArm);
#if defined(__x86_64__) || defined(__i386__)
    friend Status bind_ps2_irqs(Ps2Irqs&);
    friend Status unbind_ps2_irqs(Ps2Irqs&);
#endif
    friend class Ps2Irqs;
    Status install(IrqLine line, IrqTrigger trigger);
    friend Status unbind_input_irq(InputIrq&);
    void post(InputCount count) const;

    constexpr InputIrq(display::InputDevice& keyboard, display::InputDevice& mouse, Handler handler)
        : device_(keyboard)
        , handler_(handler)
        , auxiliary_(&mouse)
    {
    }

    static void invoke(void*, IrqLine);
    display::InputDevice& device_;
    const Handler handler_;
    display::InputDevice* const auxiliary_{};
    IrqLine line_{};
    bool bound_{};
};

#if defined(__x86_64__) || defined(__i386__)
// Either i8042 line can drain both ports.
class Ps2Irqs final
{
public:
    constexpr Ps2Irqs(display::InputDevice& keyboard, display::InputDevice& mouse, InputIrq::Handler handler)
        : keyboard_(keyboard, mouse, handler)
        , mouse_(keyboard, mouse, handler)
    {
    }

private:
    friend Status bind_ps2_irqs(Ps2Irqs&);
    friend Status unbind_ps2_irqs(Ps2Irqs&);
    InputIrq keyboard_, mouse_;
};

Status bind_ps2_irqs(Ps2Irqs&);
Status unbind_ps2_irqs(Ps2Irqs&);
#endif

// Runs pending bottom halves with the caller's kernel lock state unchanged.
// Handlers run outside the router lock and take only ranks from device up.
usize drain_platform_irqs();
// From a user-mode TrapKind::interrupt on boards whose trap path does not claim
// the line itself (Malta): claims the controller's pending line and runs its
// top half. A no-op elsewhere.
void claim_platform_irq();
// At a syscall slice boundary, accept local lines without halting, then drain.
void service_slice_interrupts();
[[nodiscard]] bool platform_irq_pending();
// Halts this CPU, interrupts masked, until it took a device line, a tick (its
// local timer on a secondary CPU) or an IPI; a top half another CPU runs ends
// the wait with an IPI. Returns at once when a line is already pending, and
// false without waiting before startup, if the profile cannot idle or this
// is a secondary CPU of a profile whose device lines reach CPU 0 only
// (x86_64 on the 8259 pair). Hold no spin lock across a device wait.
// A caller holding the kernel lock keeps it.
bool wait_for_interrupt();
// wait_for_interrupt() for a driver waiting on its own bound `line`: a top
// half of another line on another CPU sends this CPU no IPI. Both return at
// once while another CPU runs a bottom half. Neither checks a predicate.
bool wait_for_line(IrqLine line);

// Observe before testing the condition. Publish the condition before signalling.
// The object outlives every wait and signal, including on other CPUs.
class EventSequence final
{
public:
    [[nodiscard]] usize observe() const
    {
        return sequence_.load(std::memory_order_seq_cst);
    }

private:
    friend class EventWait;
    friend void signal_event(EventSequence&);
    std::atomic<usize> sequence_{};
    std::atomic<u32> waiters_{};
};

void signal_event(EventSequence& event);
// Only an explicit software event can sleep on a CPU without device lines.
inline constexpr IrqLine software_event = max_irq_lines + 1;
// One wait, with an absolute monotonic ns deadline. True means recheck,
// including after unrelated interrupts. False requires a polling fallback.
[[nodiscard]] bool wait_for_event(EventSequence& event, usize expected, u64 deadline, IrqLine line = max_irq_lines);

// CPU 0 idles without the kernel lock. A remote top half that makes a line
// pending vetoes the halt or kicks CPU 0 after admission. The caller publishes
// idle_window before sampling the absolute monotonic deadline. The maximum
// timestamp requests no timer except a narrow clock wrap guard.
bool idle_until_interrupt(u64 deadline);
[[nodiscard]] IrqStatistics platform_irq_statistics();
// One CPU's share: `delivered` top halves it ran, `serviced` lines it drained,
// `waits` it entered, `ticks` (CPU 0 only).
[[nodiscard]] IrqStatistics platform_irq_cpu_statistics(smp::CpuId cpu);
// Interrupts delivered to `line` so far (top halves run).
[[nodiscard]] usize platform_irq_delivered(IrqLine line);
[[nodiscard]] bool platform_irq_bound(IrqLine line);
// Bound handlers whose function or context lies in [begin, begin + size).
[[nodiscard]] usize platform_irq_handlers_within(uptr begin, usize size, u32 exiting = 0);
// The CPU a bound line is delivered to.
[[nodiscard]] smp::CpuId platform_irq_target(IrqLine line);
// Moves a bound line to `cpu` (an online CPU), on controllers that route, and
// pins it there: device waits no longer move it.
Status retarget_platform_irq(IrqLine line, smp::CpuId cpu);
// As `cpu` goes offline: spreads its lines over the other online CPUs.
// Hotplug clears its online bit first, so no route() names it afterwards.
// Called on `cpu` itself with interrupts masked, it then serves what its
// controller interface already accepted (an x86 vector in the local APIC's
// IRR, a source pending at its PLIC context, a GIC interrupt signalled to
// it), so the top half runs and completes there and no line is left blocked
// behind an x86 Remote IRR or an unfinished claim. Returns the lines moved.
usize retarget_platform_irqs_away(smp::CpuId cpu);
// Runs the top halves of interrupts pending at this CPU's controller
// interface, and takes its IPIs, without waiting. For a CPU spinning with
// interrupts masked, so that lines routed to it are not stalled.
void serve_local_interrupts();
// Takes the kernel lock; while another CPU holds it, serves this CPU's
// interrupts (a holder may wait for a line routed here).
void lock_kernel_serving_interrupts();

// Device event sources the kernel loop serves. A driver whose line is bound
// calls drive_events() once; from then on its bottom half posts the source and
// the loop serves the source only after a post, never by polling the device.
// A source that is not driven (no bound line, or before start_platform_irqs())
// is polled on every pass. A consumer that stops before the source is empty
// (a budget, a one-byte step) posts it again, which also keeps the loop from
// idling while an undriven source has work left.
enum class EventSource : u8
{
    console,
    input,
    network,
    audio,
};
inline constexpr usize event_source_count = 4;

struct EventStatistics
{
    bool driven{false};
    u64 posted{0};
    u64 served{0}; // Passes that served a post.
    u64 polled{0}; // Passes that polled the source before it was driven.
};

// The CPU whose kernel loop serves the event sources.
inline constexpr smp::CpuId event_consumer = 0;
void drive_events(EventSource source);
// A post from another CPU that finds the source idle sends the consumer an
// IPI, so its idle wait ends.
void post_event(EventSource source);
// True when the loop should serve `source` on this pass; consumes a post.
[[nodiscard]] bool take_event(EventSource source);
// Drops a post a consumer cannot serve (its link retired), without counting a
// served or polled pass.
void discard_event(EventSource source);
[[nodiscard]] bool event_driven(EventSource source);
// A source has a post the loop has not taken yet.
[[nodiscard]] bool events_posted();
// The wake source a waiter made ready by `source`'s events is credited to.
[[nodiscard]] sched::WakeSource event_wake_source(EventSource source);
[[nodiscard]] EventStatistics event_statistics(EventSource source);

// Timer interrupt latency: how long after its programmed expiry the kernel
// observed a timer interrupt, for the tick that ends the idle wait and for the
// tick that preempts user code. Architecture code reports `late` ticks of its
// `frequency` Hz timer counter.
enum class TimerWake : u8
{
    idle,
    user,
};
void record_timer_latency(TimerWake wake, u64 late, u64 frequency);
[[nodiscard]] time::LatencyHistogram timer_latency(TimerWake wake);

// Driver waits for a device (a block or entropy request, a blocking transmit)
// by how they waited: on the device's bound line, reading the device once and
// then only after its own interrupt (a completion the first read already saw
// counts here too), or by polling, before the service started, without a line,
// with polling selected or when wait_for_interrupt() cannot halt this CPU.
enum class DeviceWait : u8
{
    block,
    entropy,
    transmit,
    audio,
};
inline constexpr usize device_wait_count = 3;

class DeviceBinding;
struct IrqPoll;
Status bind_device_irq(DeviceBinding& binding, IrqLine line, IrqTrigger trigger);
Status unbind_device_irq(DeviceBinding& binding);

// Keep the request gate, device and completion kind together across delayed attachment.
class DeviceBinding : private NonCopyable
{
public:
    using RequestGate = smp::ServingGate<smp::LockRank::block_request>;

    [[nodiscard]] bool bound() const
    {
        return bound_;
    }

    [[nodiscard]] IrqLine line() const
    {
        return line_;
    }

    [[nodiscard]] DeviceWait kind() const
    {
        return kind_;
    }

private:
    template <DeviceWait>
    friend class DeviceIrq;
    friend class DeviceCompletion;
    friend Status poll_device_irq(DeviceBinding&, IrqPoll);
    friend Status bind_device_irq(DeviceBinding&, IrqLine, IrqTrigger);
    friend Status unbind_device_irq(DeviceBinding&);

    constexpr DeviceBinding(DeviceWait kind, void* device, IrqHandler handler)
        : kind_(kind)
        , device_(device)
        , handler_(handler)
    {
    }

    bool serialized() const;
    const DeviceWait kind_;
    void* const device_;
    const IrqHandler handler_;
    EventSequence* progress_{};
    IrqLine line_{};
    bool bound_{};
};

template <DeviceWait Kind>
class DeviceIrq final : public DeviceBinding
{
    static_assert(
        Kind == DeviceWait::block || Kind == DeviceWait::entropy || Kind == DeviceWait::transmit
        || Kind == DeviceWait::audio
    );

public:
    template <class Owner>
    constexpr DeviceIrq(Owner& device, IrqHandler handler)
        : DeviceBinding(Kind, &device, handler)
    {
    }

    RequestGate& request_gate()
    requires(Kind == DeviceWait::block || Kind == DeviceWait::entropy)
    {
        return gate_;
    }

private:
    friend class DeviceBinding;

    struct NoGate
    {
    };

    [[no_unique_address]] std::
        conditional_t<Kind == DeviceWait::block || Kind == DeviceWait::entropy, RequestGate, NoGate> gate_{};
};

// From the bound handler, with the device as callback context.
// Each call to one consumes at most one record. False means empty.
struct IrqPoll
{
    void (*notify)(void*, bool enabled){};
    bool (*one)(void*){};
    bool (*pending)(void*){};
    usize budget{64};
    u64 duration_ns{200'000};
};

Status poll_device_irq(DeviceBinding& binding, IrqPoll poll);

struct DeviceWaitStatistics
{
    usize interrupt{0};
    usize polled{0};
};

// One request, under its binding's gate. A refused wait switches this
// completion to polling even though the binding remains installed.
class DeviceCompletion final
{
public:
    explicit DeviceCompletion(const DeviceBinding& binding)
        : binding_(binding)
        , expected_(binding.bound() ? binding.progress_->observe() : 0)
        , driven_(binding.bound())
    {
    }

    DeviceCompletion(const DeviceCompletion&) = delete;
    DeviceCompletion& operator=(const DeviceCompletion&) = delete;

    [[nodiscard]] bool interrupt_mode() const
    {
        return driven_ && !counted_;
    }

    // Preserve the bounded retry for drivers without a request deadline.
    [[nodiscard]] bool wait()
    {
        constexpr u64 retry = 10'000'000;
        const auto now = arch::monotonic_nanoseconds();
        if (!now || now.value() >= ~u64{0} - retry)
        {
            driven_ = false;
            return false;
        }
        return wait(now.value() + retry);
    }

    [[nodiscard]] bool wait(u64 deadline)
    {
        if (!interrupt_mode() || !wait_for_event(*binding_.progress_, expected_, deadline, binding_.line()))
        {
            driven_ = false;
            return false;
        }
        static_cast<void>(drain_platform_irqs());
        expected_ = binding_.progress_->observe();
        return true;
    }

private:
    friend void count_device_wait(DeviceCompletion&);
    const DeviceBinding& binding_;
    usize expected_;
    bool driven_;
    bool counted_{};
};

void count_device_wait(DeviceCompletion& completion);
[[nodiscard]] DeviceWaitStatistics device_wait_statistics(DeviceWait device);

// Board routing for device drivers: the platform line a device interrupts on.
struct PlatformLine
{
    IrqLine line{};
    IrqTrigger trigger{IrqTrigger::level};
};

#if defined(__x86_64__) || defined(__i386__)
// Shared PS/2 lines follow the same firmware overrides as the rescue handlers.
[[nodiscard]] Result<PlatformLine> isa_irq_line(u8 irq, IrqTrigger trigger);
#endif
// QEMU virt's virtio-mmio transport `slot` (arm32, aarch64, rv64, rv32).
[[nodiscard]] Result<PlatformLine> virtio_mmio_line(usize slot);
// PCI bus 0 device `device`, interrupt pin `pin` (1 = INTA .. 4 = INTD).
// `interrupt_line` is its configuration register 0x3c, which only boards whose
// firmware routes INTx (the PC's SeaBIOS) fill in. On x86_64 routing through
// the I/O APIC the line is the GSI that ISA IRQ reaches (MADT overrides).
[[nodiscard]] Result<PlatformLine> pci_intx_line(u8 device, u8 pin, u8 interrupt_line);

} // namespace ok::interrupt

// Architecture trap entry points, called with interrupts disabled.
extern "C" void ok_interrupt_top_half(ok::interrupt::IrqLine line);
extern "C" void ok_interrupt_tick();
// An IPI reached this CPU: its interrupt wait ends as after a tick.
extern "C" void ok_interrupt_wake();
// Optional platform hook run once by start_platform_irqs() to bind the
// platform's own devices (for example the console UART).
extern "C" ok::Status ok_platform_bind_irqs() __attribute__((weak));
