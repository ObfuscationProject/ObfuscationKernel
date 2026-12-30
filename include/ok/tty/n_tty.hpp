#pragma once

#include "ok/core/byte_ring.hpp"
#include "ok/tty/termios.hpp"

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <span>

// The N_TTY line discipline as a value: input editing, echo, output post
// processing and read planning over fixed buffers. It owns no clock, sends no
// signal and wakes nobody. receive() reports signals, flushes and readiness
// changes; plan_read() reports what a read may copy now or how it must wait
// (including the VTIME timer length); the owner arms waits and timers and moves
// echo and output bytes to their device.
namespace ok::tty
{

// Destination for pending echo: put() takes a prefix and returns how much it took.
template <class Sink>
concept EchoSink = requires(Sink& sink, std::span<const std::byte> bytes) {
    { sink.put(bytes) } -> std::convertible_to<usize>;
};

template <usize ReadCapacity = 4096, usize EchoCapacity = 512>
requires(std::has_single_bit(ReadCapacity) && ReadCapacity >= 64 && EchoCapacity >= 16)
class NTty final
{
public:
    static constexpr usize read_capacity = ReadCapacity;
    static constexpr usize echo_capacity = EchoCapacity;
    static constexpr usize max_signals = 8;

    enum class ReadWait : u8
    {
        none,        // copy `copy` bytes now (possibly 0: EOF or an expired/zero timer)
        input,       // wait for input; no timer
        minimum,     // some input, fewer than VMIN bytes; no timer
        interbyte,   // some input, fewer than VMIN; arm (and on new input re-arm) the VTIME timer
        timeout,     // VMIN 0: arm the VTIME timer once from the start of the read
        would_block, // nonblocking and nothing to return: EAGAIN
    };

    struct ReadPlan
    {
        usize copy{}, consume{};
        ReadWait wait{ReadWait::none};
        u8 timer_deciseconds{};
        u64 revision{};

        [[nodiscard]] constexpr u64 timer_nanoseconds() const
        {
            return u64{timer_deciseconds} * 100'000'000ULL;
        }
    };

    struct Input
    {
        usize consumed{}, stored{};
        std::array<TerminalSignal, max_signals> signals{};
        u8 signal_count{};
        bool flush_peer_output{}, became_readable{}, echoed{}, stop_output{}, start_output{}, dropped{};
    };

    struct Output
    {
        usize consumed{}, produced{};
    };

    constexpr NTty() = default;

    // Feeds terminal input. Bytes that need buffer room and find none stop the
    // call (backpressure) unless `drop_when_full`, which drops them and counts an
    // overrun. A signal character beyond `signal_budget` also stops the call.
    constexpr Input receive(
        const Termios& termios,
        std::span<const std::byte> input,
        u8 signal_budget,
        bool drop_when_full
    )
    {
        Input result{};
        const bool readable = poll_readable(termios);
        const usize budget = signal_budget < max_signals ? signal_budget : max_signals;
        const u64 echoed = echo_written_;
        if !consteval
        {
            constexpr u32 translate = iflag::istrip | iflag::igncr | iflag::icrnl | iflag::inlcr | iflag::ixon;
            if (!drop_when_full && !lnext_ && !(termios.iflag & translate)
                && !(termios.lflag & (lflag::icanon | lflag::isig | lflag::echo)))
            {
                const auto space = ReadCapacity - (read_head_ - read_tail_);
                const auto count = input.size() < space ? input.size() : space;
                if (count && read_head_ == canon_head_)
                {
                    settle_line();
                }
                // Discard clears the line markers before these slots can be reused.
                bulk::ring_write(read_, mask(read_head_), input.data(), count);
                read_head_ += count;
                received_ += count;
                result.consumed = result.stored = count;
                input = {};
            }
        }
        for (const std::byte value : input)
        {
            if (!receive_byte(termios, static_cast<u8>(value), budget, drop_when_full, result))
            {
                break;
            }
            ++result.consumed;
        }
        if (result.consumed)
        {
            ++revision_;
        }
        if (echo_rebase_)
        {
            rebase_columns();
        }
        result.echoed = echo_written_ != echoed;
        result.became_readable = !readable && poll_readable(termios);
        return result;
    }

    // Unprocessed output leaves the cursor unchanged. Pending echo was drained.
    constexpr void raw_output()
    {
        disturb_line();
    }

    // OPOST output of program data into `out`. A byte is consumed only when its
    // whole expansion fits, so CR LF is never split.
    constexpr Output process_output(const Termios& termios, std::span<const std::byte> in, std::span<std::byte> out)
    {
        Output result{};
        // Echo still pending is written after this output, so the output starts
        // where the written bytes left the cursor.
        column_ = written_column_;
        canon_column_ = written_canon_column_;
        while (result.consumed < in.size())
        {
            const int produced = output_char(
                termios,
                static_cast<u8>(in[result.consumed]),
                out.size() - result.produced,
                [&](u8 byte) { out[result.produced++] = std::byte{byte}; }
            );
            if (produced < 0)
            {
                break;
            }
            ++result.consumed;
        }
        if (result.produced)
        {
            disturb_line();
        }
        sync_written_columns();
        rebase_columns();
        return result;
    }

    constexpr usize take_echo(std::span<std::byte> out)
    {
        usize count = 0;
        for (; count < out.size() && echo_size_; ++count)
        {
            out[count] = echo_[echo_head_];
            write_echo_byte();
        }
        if (!echo_size_)
        {
            settle_echo();
        }
        return count;
    }

    template <EchoSink Sink>
    constexpr usize drain_echo(Sink& sink)
    {
        usize total = 0;
        while (echo_size_)
        {
            const usize run = echo_head_ + echo_size_ <= EchoCapacity ? echo_size_ : EchoCapacity - echo_head_;
            usize taken = sink.put(std::span<const std::byte>{echo_.data() + echo_head_, run});
            taken = taken < run ? taken : run;
            for (usize index = 0; index < taken; ++index)
            {
                write_echo_byte();
            }
            total += taken;
            if (taken < run)
            {
                break;
            }
        }
        if (!echo_size_)
        {
            settle_echo();
        }
        return total;
    }

    // Bytes that left here, echo perhaps among them, were discarded unread.
    constexpr void output_discarded()
    {
        disturb_line();
    }

    [[nodiscard]] constexpr usize echo_pending() const
    {
        return echo_size_;
    }

    [[nodiscard]] constexpr ReadPlan plan_read(
        const Termios& termios,
        usize count,
        bool nonblocking,
        bool timer_expired
    ) const
    {
        ReadPlan plan{};
        plan.revision = revision_;
        if (!count)
        {
            return plan;
        }
        const usize available = read_head_ - read_tail_;
        if (termios.lflag & lflag::icanon)
        {
            if (canon_head_ == read_tail_)
            {
                plan.wait = nonblocking ? ReadWait::would_block : ReadWait::input;
                return plan;
            }
            const usize span = canon_head_ - read_tail_ < count ? canon_head_ - read_tail_ : count;
            for (usize offset = 0; offset < span; ++offset)
            {
                if (line_end(read_tail_ + offset))
                {
                    // A terminator stored as 0 is the EOF mark: consumed, never copied.
                    plan.consume = offset + 1;
                    plan.copy = at(read_tail_ + offset) ? offset + 1 : offset;
                    return plan;
                }
            }
            plan.copy = plan.consume = span;
            // Filling the buffer exactly also skips an EOF mark that follows (canon_skip_eof).
            const usize next = read_tail_ + span;
            if (span == count && next != canon_head_ && line_end(next) && !at(next))
            {
                ++plan.consume;
            }
            return plan;
        }
        const usize vmin = termios[Cc::min], vtime = termios[Cc::time];
        const usize take = available < count ? available : count;
        if (nonblocking)
        {
            if (!available && (vmin || vtime))
            {
                plan.wait = ReadWait::would_block;
            }
            plan.copy = plan.consume = take;
            return plan;
        }
        if (!vmin && !vtime)
        {
            plan.copy = plan.consume = take;
            return plan;
        }
        if (!vmin)
        {
            if (available || timer_expired)
            {
                plan.copy = plan.consume = take;
            }
            else
            {
                plan.wait = ReadWait::timeout;
                plan.timer_deciseconds = static_cast<u8>(vtime);
            }
            return plan;
        }
        const usize needed = vmin < count ? vmin : count;
        if (available >= needed || (available && vtime && timer_expired))
        {
            plan.copy = plan.consume = take;
            return plan;
        }
        if (!available)
        {
            plan.wait = ReadWait::input;
        }
        else if (!vtime)
        {
            plan.wait = ReadWait::minimum;
        }
        else
        {
            plan.wait = ReadWait::interbyte;
            plan.timer_deciseconds = static_cast<u8>(vtime);
        }
        return plan;
    }

    // Copies planned bytes from `offset` on without consuming them, so an owner
    // can move a large read in chunks and consume only after every copy worked.
    constexpr usize preview(const ReadPlan& plan, std::span<std::byte> out, usize offset = 0) const
    {
        if (offset >= plan.copy)
        {
            return 0;
        }
        const usize count = plan.copy - offset < out.size() ? plan.copy - offset : out.size();
        if consteval
        {
            for (usize index = 0; index < count; ++index)
            {
                out[index] = std::byte{at(read_tail_ + offset + index)};
            }
        }
        else
        {
            bulk::ring_read(read_, mask(read_tail_ + offset), out.data(), count);
        }
        return count;
    }

    // Consumes a plan; refused when the state changed since the plan was made.
    constexpr bool consume(const ReadPlan& plan)
    {
        if (plan.revision != revision_ || plan.consume > read_head_ - read_tail_)
        {
            return false;
        }
        if consteval
        {
            for (usize index = 0; index < plan.consume; ++index)
            {
                set_line_end(read_tail_, false);
                erase(read_[mask(read_tail_++)]);
            }
        }
        else
        {
            bulk::ring_zero(read_, mask(read_tail_), plan.consume);
            usize left = plan.consume;
            while (left && read_tail_ % 8)
            {
                set_line_end(read_tail_++, false);
                --left;
            }
            bulk::ring_zero(line_end_, mask(read_tail_) / 8, left / 8);
            read_tail_ += left - left % 8;
            for (usize i = 0; i < left % 8; ++i)
            {
                set_line_end(read_tail_++, false);
            }
        }
        if (canon_head_ - read_tail_ > read_head_ - read_tail_)
        {
            canon_head_ = read_tail_; // Non-canonical reads may pass a stale canonical head.
        }
        if (plan.consume)
        {
            ++revision_;
        }
        return true;
    }

    // n_tty_set_termios: an ICANON change pushes pending input as one line or
    // makes it all readable. Returns whether the terminal became readable.
    constexpr bool set_termios(const Termios& old, const Termios& next)
    {
        const bool readable = poll_readable(old);
        if ((old.lflag ^ next.lflag) & lflag::icanon)
        {
            line_end_ = {};
            if (!(next.lflag & lflag::icanon) || read_head_ == read_tail_)
            {
                canon_head_ = read_tail_;
            }
            else
            {
                set_line_end(read_head_ - 1, true);
                canon_head_ = read_head_;
            }
            lnext_ = false;
        }
        if ((old.iflag & iflag::ixon) && !(next.iflag & iflag::ixon))
        {
            output_stopped_ = false;
        }
        ++revision_;
        return !readable && poll_readable(next);
    }

    // TCIFLUSH / TCSETSF / ISIG flush: discards (and clears) unread input. A
    // pending LNEXT survives, as with Linux reset_buffer_flags.
    constexpr void flush_input()
    {
        if consteval
        {
            for (; read_tail_ != read_head_; ++read_tail_)
            {
                erase(read_[mask(read_tail_)]);
            }
        }
        else
        {
            bulk::ring_zero(read_, mask(read_tail_), read_head_ - read_tail_);
        }
        line_end_ = {};
        read_head_ = read_tail_ = canon_head_ = 0;
        ++revision_;
    }

    // Hangup: input and echo are discarded and cleared, LNEXT, columns and flow
    // reset (Linux reopens the line discipline with fresh state).
    constexpr void hangup()
    {
        flush_input();
        clear_echo();
        lnext_ = false;
        column_ = canon_column_ = 0;
        sync_written_columns();
        output_stopped_ = false;
    }

    [[nodiscard]] constexpr bool poll_readable(const Termios& termios) const
    {
        if (termios.lflag & lflag::icanon)
        {
            return canon_head_ != read_tail_;
        }
        const usize vmin = termios[Cc::min];
        const usize amount = !termios[Cc::time] && vmin ? vmin : 1;
        return read_head_ - read_tail_ >= amount;
    }

    // FIONREAD: canonical counts complete lines without their EOF marks.
    [[nodiscard]] constexpr usize inq(const Termios& termios) const
    {
        if (!(termios.lflag & lflag::icanon))
        {
            return read_head_ - read_tail_;
        }
        usize count = canon_head_ - read_tail_;
        for (usize index = read_tail_; index != canon_head_; ++index)
        {
            if (line_end(index) && !at(index))
            {
                --count;
            }
        }
        return count;
    }

    // Bytes a writer may push now (master writability), as n_tty receive_room:
    // canonical input stops one slot short, but without a complete line it
    // always takes one more byte (which overwrites the last slot).
    [[nodiscard]] constexpr usize room(const Termios& termios) const
    {
        const usize used = read_head_ - read_tail_;
        if (!(termios.lflag & lflag::icanon))
        {
            return ReadCapacity - used;
        }
        if (canon_head_ == read_tail_)
        {
            return used + 1 < ReadCapacity ? ReadCapacity - 1 - used : 1;
        }
        return used + 1 < ReadCapacity ? ReadCapacity - 1 - used : 0;
    }

    // Preflight literal text under the same hold as receive(). A control
    // character is a command even where only the program interprets it: a
    // carriage return runs the line of a shell that edits in raw mode. Keep
    // the canonical delimiter slot even when room() allows overwriting it.
    [[nodiscard]] constexpr Status check_text(const Termios& termios, std::span<const std::byte> text) const
    {
        for (auto byte : text)
        {
            const auto value = static_cast<u8>(byte);
            if (control(value) || ((termios.iflag & iflag::istrip) && value >= 128) || special(termios, value))
            {
                return Status::invalid_argument("terminal would interpret converted text");
            }
        }
        const usize reserve = (termios.lflag & lflag::icanon) != 0;
        if (buffered() + reserve > ReadCapacity || text.size() > ReadCapacity - buffered() - reserve)
        {
            return Status::would_block("terminal text does not fit");
        }
        return {};
    }

    // Output room the OPOST expansion of `value` needs now: process_output
    // consumes a byte only when its whole expansion (CR LF, an XTABS tab) fits.
    [[nodiscard]] constexpr usize output_width(const Termios& termios, u8 value) const
    {
        if (!(termios.oflag & oflag::opost))
        {
            return 1;
        }
        if (value == '\n' && (termios.oflag & oflag::onlcr))
        {
            return 2;
        }
        if (value == '\t' && (termios.oflag & oflag::tabdly) == oflag::xtabs)
        {
            return 8 - (column_ & 7);
        }
        return 1;
    }

    // Whether receive() would report `value` as an ISIG signal character now.
    [[nodiscard]] constexpr bool signal_character(const Termios& termios, u8 value) const
    {
        if (termios.iflag & iflag::istrip)
        {
            value &= 0x7f;
        }
        return !lnext_ && (termios.lflag & lflag::isig)
               && (is(termios, Cc::intr, value) || is(termios, Cc::quit, value) || is(termios, Cc::susp, value));
    }

    [[nodiscard]] constexpr usize buffered() const
    {
        return read_head_ - read_tail_;
    }

    constexpr void resume_output()
    {
        output_stopped_ = false;
    }

    [[nodiscard]] constexpr bool output_stopped() const
    {
        return output_stopped_;
    }

    [[nodiscard]] constexpr u32 column() const
    {
        return column_;
    }

    [[nodiscard]] constexpr u64 revision() const
    {
        return revision_;
    }

    [[nodiscard]] constexpr u64 received() const
    {
        return received_;
    }

    [[nodiscard]] constexpr u32 echo_discarded() const
    {
        return echo_discarded_;
    }

    [[nodiscard]] constexpr u32 overruns() const
    {
        return overruns_;
    }

    // Diagnostic: every byte outside the unread input and pending echo is zero.
    [[nodiscard]] constexpr bool cleared_outside_live_bytes() const
    {
        for (usize index = 0; index < ReadCapacity; ++index)
        {
            if (((index - read_tail_) & (ReadCapacity - 1)) >= read_head_ - read_tail_ && read_[index])
            {
                return false;
            }
        }
        for (usize index = 0; index < EchoCapacity; ++index)
        {
            if ((index + EchoCapacity - echo_head_) % EchoCapacity >= echo_size_ && echo_[index] != std::byte{})
            {
                return false;
            }
        }
        return true;
    }

private:
    [[nodiscard]] static constexpr usize mask(usize index)
    {
        return index & (ReadCapacity - 1);
    }

    [[nodiscard]] static constexpr bool control(u8 value)
    {
        return value < 0x20 || value == 0x7f;
    }

    [[nodiscard]] static constexpr bool continuation(const Termios& termios, u8 value)
    {
        return (termios.iflag & iflag::iutf8) && (value & 0xc0) == 0x80;
    }

    // Linux ctype isalnum over Latin-1, used by WERASE.
    [[nodiscard]] static constexpr bool word(u8 value)
    {
        return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z')
               || value == '_' || (value >= 0xc0 && value != 0xd7 && value != 0xf7);
    }

    // _POSIX_VDISABLE is 0: an unset slot never matches input.
    [[nodiscard]] static constexpr bool is(const Termios& termios, Cc slot, u8 value)
    {
        return termios[slot] && termios[slot] == value;
    }

    static constexpr void erase(u8& byte)
    {
        if consteval
        {
            byte = 0;
        }
        else
        {
            *reinterpret_cast<volatile u8*>(&byte) = 0;
        }
    }

    static constexpr void erase(std::byte& byte)
    {
        if consteval
        {
            byte = std::byte{};
        }
        else
        {
            *reinterpret_cast<volatile u8*>(&byte) = 0;
        }
    }

    [[nodiscard]] constexpr u8 at(usize index) const
    {
        return read_[mask(index)];
    }

    [[nodiscard]] constexpr bool line_end(usize index) const
    {
        return (line_end_[mask(index) / 8] >> (mask(index) % 8)) & 1U;
    }

    constexpr void set_line_end(usize index, bool value)
    {
        const u8 bit = static_cast<u8>(1U << (mask(index) % 8));
        auto& cell = line_end_[mask(index) / 8];
        cell = value ? static_cast<u8>(cell | bit) : static_cast<u8>(cell & ~bit);
    }

    // The n_tty char_map: which bytes take the special path under `termios`.
    [[nodiscard]] static constexpr bool special(const Termios& termios, u8 value)
    {
        if (!value)
        {
            return false;
        }
        const u32 input = termios.iflag, local = termios.lflag;
        if (value == '\r' && (input & (iflag::igncr | iflag::icrnl)))
        {
            return true;
        }
        if (value == '\n' && (input & iflag::inlcr))
        {
            return true;
        }
        if (local & lflag::icanon)
        {
            if (value == '\n' || is(termios, Cc::erase, value) || is(termios, Cc::kill, value)
                || is(termios, Cc::eof, value) || is(termios, Cc::eol, value))
            {
                return true;
            }
            if ((local & lflag::iexten)
                && (is(termios, Cc::werase, value) || is(termios, Cc::lnext, value) || is(termios, Cc::eol2, value)
                    || ((local & lflag::echo) && is(termios, Cc::reprint, value))))
            {
                return true;
            }
        }
        if ((input & iflag::ixon) && (is(termios, Cc::start, value) || is(termios, Cc::stop, value)))
        {
            return true;
        }
        return (local & lflag::isig)
               && (is(termios, Cc::intr, value) || is(termios, Cc::quit, value) || is(termios, Cc::susp, value));
    }

    // No room for a byte: backpressure (false), or a counted overrun.
    constexpr bool full(bool drop_when_full, Input& result)
    {
        if (!drop_when_full)
        {
            return false;
        }
        ++overruns_;
        result.dropped = true;
        return true;
    }

    // n_tty_receive_buf_common: once canonical input reaches the last slot it
    // goes on only while no line is queued, and a byte arriving at a full
    // buffer first takes back the newest stored byte, so every special
    // character still works and an ordinary byte overwrites the last slot.
    // With a line queued every byte waits.
    constexpr bool canonical_room(const Termios& termios)
    {
        const usize used = read_head_ - read_tail_;
        if (!(termios.lflag & lflag::icanon) || used + 1 < ReadCapacity)
        {
            return true;
        }
        if (canon_head_ != read_tail_)
        {
            return false;
        }
        if (used == ReadCapacity)
        {
            disturb_line(); // Its echo stays.
            --read_head_;
            erase(read_[mask(read_head_)]);
            set_line_end(read_head_, false);
            ++revision_;
        }
        return true;
    }

    constexpr void put(u8 value, bool terminator)
    {
        read_[mask(read_head_)] = value;
        set_line_end(read_head_, terminator);
        ++read_head_;
        ++received_;
        if (terminator)
        {
            canon_head_ = read_head_;
        }
    }

    // Echo is generated through the output path at once, so column_ is where
    // the cursor stands once all pending echo is written. Like Linux, which
    // moves its column only for echo it writes, the written_* columns follow
    // the bytes the owner takes; echo that is discarded (ISIG flush) or
    // dropped (ring overflow) never moves the cursor. Each echo byte records
    // how it moves the columns so a partial take stays exact.
    static constexpr u8 echo_plain = 0, echo_inert = 1, echo_home = 2, echo_tab_erase = 3, echo_move = 3,
                        echo_set_canon = 4;

    // The column effect of one written echo byte (do_output_char, replayed).
    static constexpr void advance(u32& column, u32& canon, u8 value, u8 effect)
    {
        if (effect & echo_set_canon)
        {
            canon = column;
        }
        if ((effect & echo_move) == echo_inert)
        {
            return;
        }
        if ((effect & echo_move) == echo_home)
        {
            column = canon = 0;
            return;
        }
        switch (value)
        {
            case '\n':
                canon = column;
                break;
            case '\r':
                column = canon = 0;
                break;
            case '\t':
                column += 8 - (column & 7);
                break;
            case '\b':
                if (column)
                {
                    --column;
                }
                break;
            default:
                if (!control(value))
                {
                    ++column;
                }
                break;
        }
    }

    constexpr void push_echo(u8 value, u8 effect = echo_plain)
    {
        if (canon_mark_)
        {
            effect |= echo_set_canon;
            canon_mark_ = false;
        }
        if (echo_size_ == EchoCapacity)
        {
            echo_[echo_head_] = std::byte{};
            echo_effect_[echo_head_] = 0;
            echo_head_ = (echo_head_ + 1) % EchoCapacity;
            --echo_size_;
            ++echo_discarded_;
            echo_rebase_ = true;
            disturb_line();
            if ((effect & echo_move) == echo_tab_erase)
            {
                return;
            }
        }
        const usize slot = (echo_head_ + echo_size_) % EchoCapacity;
        echo_[slot] = std::byte{value};
        echo_effect_[slot] = effect;
        ++echo_size_;
        ++echo_written_;
    }

    // Called when the line's input no longer tells what its cells show:
    // program output, lost echo, echo of a byte that is not in the input, or a
    // control sent as itself. How far a tab moved is then unknown. The erase of
    // a tab then takes back nothing: it must never reach cells that the tab
    // did not move over. Erases still pending were computed before and go too.
    constexpr void disturb_line()
    {
        if (line_disturbed_)
        {
            return; // No tab erase was queued since.
        }
        line_disturbed_ = true;
        usize kept = 0;
        for (usize index = 0; index < echo_size_; ++index)
        {
            const usize from = (echo_head_ + index) % EchoCapacity, to = (echo_head_ + kept) % EchoCapacity;
            const auto byte = echo_[from];
            const u8 effect = echo_effect_[from];
            erase(echo_[from]);
            echo_effect_[from] = 0;
            if ((effect & echo_move) != echo_tab_erase)
            {
                echo_[to] = byte;
                echo_effect_[to] = effect;
                ++kept;
            }
        }
        echo_size_ = kept;
    }

    // The line starts, or is echoed afresh, where the cursor is known.
    constexpr void settle_line()
    {
        if (echo_rebase_)
        {
            rebase_columns();
        }
        line_disturbed_ = false;
    }

    // The owner took the oldest pending byte: it is written.
    constexpr void write_echo_byte()
    {
        advance(written_column_, written_canon_column_, static_cast<u8>(echo_[echo_head_]), echo_effect_[echo_head_]);
        erase(echo_[echo_head_]);
        echo_effect_[echo_head_] = 0;
        echo_head_ = (echo_head_ + 1) % EchoCapacity;
        --echo_size_;
    }

    constexpr void settle_echo()
    {
        echo_head_ = 0;
        sync_written_columns();
    }

    constexpr void sync_written_columns()
    {
        written_column_ = column_;
        written_canon_column_ = canon_column_;
    }

    // The cursor once the pending echo is written after the written bytes.
    constexpr void rebase_columns()
    {
        column_ = written_column_;
        canon_column_ = written_canon_column_;
        for (usize index = 0; index < echo_size_; ++index)
        {
            const usize slot = (echo_head_ + index) % EchoCapacity;
            advance(column_, canon_column_, static_cast<u8>(echo_[slot]), echo_effect_[slot]);
        }
        echo_rebase_ = false;
    }

    constexpr void clear_echo()
    {
        if consteval
        {
            echo_ = {};
        }
        else
        {
            bulk::fill(echo_.data(), 0, echo_.size());
        }
        echo_effect_ = {};
        echo_head_ = echo_size_ = 0;
        canon_mark_ = echo_rebase_ = false;
    }

    // ISIG flush: pending echo is discarded unwritten, the cursor stays put.
    constexpr void discard_echo()
    {
        clear_echo();
        column_ = written_column_;
        canon_column_ = written_canon_column_;
    }

    constexpr void echo_raw(const Termios& termios, u8 value)
    {
        const u32 out = termios.oflag;
        output_char(
            termios,
            value,
            EchoCapacity,
            [&](u8 byte)
            {
                u8 effect = echo_plain;
                if (!(out & oflag::opost) || continuation(termios, byte))
                {
                    effect = echo_inert;
                }
                else if (byte == '\n')
                {
                    effect = (out & oflag::onlret) ? echo_home : value == '\r' ? echo_inert : echo_plain;
                }
                push_echo(byte, effect);
            }
        );
    }

    constexpr void echo_char(const Termios& termios, u8 value)
    {
        if ((termios.lflag & lflag::echoctl) && control(value) && value != '\t')
        {
            push_echo('^');
            push_echo(static_cast<u8>(value ^ 0x40));
            column_ += 2;
            return;
        }
        if (control(value) && value != '\t')
        {
            disturb_line(); // The terminal may move its cursor.
        }
        echo_raw(termios, value);
    }

    // n_tty echo_set_canon_col: the line start column, applied with the echo.
    constexpr void echo_visible(const Termios& termios, u8 value)
    {
        if (canon_head_ == read_head_)
        {
            canon_column_ = column_;
            canon_mark_ = true;
        }
        echo_char(termios, value);
        if (canon_mark_)
        {
            canon_mark_ = false;
            if (!echo_size_)
            {
                written_canon_column_ = canon_column_;
            }
        }
    }

    // do_output_char: the produced byte count, or -1 when `space` is too small.
    template <class Put>
    constexpr int output_char(const Termios& termios, u8 value, usize space, Put&& emit)
    {
        if (!space)
        {
            return -1;
        }
        if (!(termios.oflag & oflag::opost))
        {
            emit(value);
            return 1;
        }
        const u32 out = termios.oflag;
        switch (value)
        {
            case '\n':
                if (out & oflag::onlret)
                {
                    column_ = 0;
                }
                if (out & oflag::onlcr)
                {
                    if (space < 2)
                    {
                        return -1;
                    }
                    canon_column_ = column_ = 0;
                    emit('\r');
                    emit('\n');
                    return 2;
                }
                canon_column_ = column_;
                break;
            case '\r':
                if ((out & oflag::onocr) && !column_)
                {
                    return 0;
                }
                if (out & oflag::ocrnl)
                {
                    value = '\n';
                    if (out & oflag::onlret)
                    {
                        canon_column_ = column_ = 0;
                    }
                    break;
                }
                canon_column_ = column_ = 0;
                break;
            case '\t':
            {
                const u32 spaces = 8 - (column_ & 7);
                if ((out & oflag::tabdly) == oflag::xtabs)
                {
                    if (space < spaces)
                    {
                        return -1;
                    }
                    column_ += spaces;
                    for (u32 index = 0; index < spaces; ++index)
                    {
                        emit(' ');
                    }
                    return static_cast<int>(spaces);
                }
                column_ += spaces;
                break;
            }
            case '\b':
                if (column_)
                {
                    --column_;
                }
                break;
            default:
                if (!control(value) && !continuation(termios, value))
                {
                    ++column_;
                }
                break;
        }
        emit(value);
        return 1;
    }

    constexpr void echo_erase_tab(u32 columns, bool after_tab)
    {
        columns &= 7;
        if (!after_tab)
        {
            columns += canon_column_;
        }
        for (u32 count = 8 - (columns & 7); count && !line_disturbed_; --count)
        {
            push_echo('\b', echo_tab_erase);
            if (column_)
            {
                --column_;
            }
        }
    }

    // n_tty eraser() for VERASE, VWERASE and VKILL (ECHOPRT is not acted on).
    constexpr void eraser(const Termios& termios, u8 value)
    {
        if (read_head_ == canon_head_)
        {
            return;
        }
        enum class Kind : u8
        {
            erase,
            word,
            kill
        } kind = Kind::kill;
        const u32 local = termios.lflag;
        const bool echo = local & lflag::echo;
        if (is(termios, Cc::erase, value))
        {
            kind = Kind::erase;
        }
        else if (is(termios, Cc::werase, value))
        {
            kind = Kind::word;
        }
        else if (!echo || !(local & lflag::echok) || !(local & lflag::echoke) || !(local & lflag::echoe))
        {
            while (read_head_ != canon_head_)
            {
                erase(read_[mask(--read_head_)]);
            }
            if (echo)
            {
                echo_char(termios, termios[Cc::kill]);
                if (local & lflag::echok)
                {
                    echo_raw(termios, '\n');
                }
            }
            return;
        }
        usize alnums = 0;
        while (read_head_ != canon_head_)
        {
            usize head = read_head_;
            u8 last{};
            do
            {
                last = at(--head);
            } while (continuation(termios, last) && head != canon_head_);
            if (continuation(termios, last))
            {
                break; // Never erase part of a character.
            }
            if (kind == Kind::word)
            {
                if (word(last))
                {
                    ++alnums;
                }
                else if (alnums)
                {
                    break;
                }
            }
            while (read_head_ != head)
            {
                erase(read_[mask(--read_head_)]);
            }
            if (echo)
            {
                if (kind == Kind::erase && !(local & lflag::echoe))
                {
                    disturb_line();
                    echo_char(termios, termios[Cc::erase]);
                }
                else if (last == '\t')
                {
                    u32 columns = 0;
                    bool after_tab = false;
                    for (usize tail = read_head_; tail != canon_head_;)
                    {
                        const u8 before = at(--tail);
                        if (before == '\t')
                        {
                            after_tab = true;
                            break;
                        }
                        if (control(before))
                        {
                            columns += (local & lflag::echoctl) ? 2 : 0;
                        }
                        else if (!continuation(termios, before))
                        {
                            ++columns;
                        }
                    }
                    echo_erase_tab(columns, after_tab);
                }
                else
                {
                    const usize rubouts = control(last) ? ((local & lflag::echoctl) ? 2 : 0) : 1;
                    for (usize index = 0; index < rubouts; ++index)
                    {
                        echo_raw(termios, '\b');
                        echo_raw(termios, ' ');
                        echo_raw(termios, '\b');
                    }
                }
            }
            if (kind == Kind::erase)
            {
                break;
            }
        }
    }

    // How a stored byte is echoed under ECHO: as typed (ECHOCTL applies), as a
    // plain newline (non-canonical special path), as a line end (NL also under
    // ECHONL) or not at all (the EOF mark).
    enum class Echo : u8
    {
        visible,
        newline_raw,
        line,
        none
    };

    // Stores one byte with its echo; false means backpressure. Canonical room
    // was settled before the byte was processed.
    constexpr bool store(
        const Termios& termios,
        u8 value,
        bool terminator,
        bool drop_when_full,
        Input& result,
        Echo mode
    )
    {
        if (read_head_ - read_tail_ >= ReadCapacity)
        {
            return full(drop_when_full, result);
        }
        if (read_head_ == canon_head_)
        {
            settle_line();
        }
        const u32 local = termios.lflag;
        if (mode == Echo::line ? (local & (lflag::echo | lflag::echonl)) : mode != Echo::none && (local & lflag::echo))
        {
            if (mode == Echo::line || (mode == Echo::newline_raw && value == '\n'))
            {
                echo_raw(termios, '\n');
            }
            else
            {
                echo_visible(termios, value);
            }
        }
        put(value, terminator);
        ++result.stored;
        return true;
    }

    constexpr bool receive_byte(const Termios& termios, u8 value, usize budget, bool drop_when_full, Input& result)
    {
        if (!canonical_room(termios))
        {
            return full(drop_when_full, result);
        }
        const u32 input = termios.iflag, local = termios.lflag;
        if (input & iflag::istrip)
        {
            value &= 0x7f;
        }
        if (lnext_)
        {
            if (!store(termios, value, false, drop_when_full, result, Echo::visible))
            {
                return false;
            }
            lnext_ = false;
            return true;
        }
        if (!special(termios, value))
        {
            return store(termios, value, false, drop_when_full, result, Echo::visible);
        }
        if ((input & iflag::ixon) && (is(termios, Cc::start, value) || is(termios, Cc::stop, value)))
        {
            output_stopped_ = !is(termios, Cc::start, value);
            (output_stopped_ ? result.stop_output : result.start_output) = true;
            return true;
        }
        if (local & lflag::isig)
        {
            const TerminalSignal signal = is(termios, Cc::intr, value)   ? TerminalSignal::interrupt
                                          : is(termios, Cc::quit, value) ? TerminalSignal::quit
                                          : is(termios, Cc::susp, value) ? TerminalSignal::suspend
                                                                         : TerminalSignal::hup;
            if (signal != TerminalSignal::hup)
            {
                if (result.signal_count >= budget)
                {
                    return false;
                }
                result.signals[result.signal_count++] = signal;
                if (!(local & lflag::noflsh))
                {
                    flush_input();
                    discard_echo();
                    result.flush_peer_output = true;
                }
                if ((input & iflag::ixon) && output_stopped_)
                {
                    output_stopped_ = false;
                    result.start_output = true;
                }
                if (local & lflag::echo)
                {
                    disturb_line();
                    echo_char(termios, value);
                }
                return true;
            }
        }
        if (value == '\r')
        {
            if (input & iflag::igncr)
            {
                return true;
            }
            if (input & iflag::icrnl)
            {
                value = '\n';
            }
        }
        else if (value == '\n' && (input & iflag::inlcr))
        {
            value = '\r';
        }
        if (local & lflag::icanon)
        {
            const bool echo = local & lflag::echo, extended = local & lflag::iexten;
            if (is(termios, Cc::erase, value) || is(termios, Cc::kill, value)
                || (extended && is(termios, Cc::werase, value)))
            {
                eraser(termios, value);
                return true;
            }
            if (extended && is(termios, Cc::lnext, value))
            {
                lnext_ = true;
                if (echo && (local & lflag::echoctl))
                {
                    echo_raw(termios, '^');
                    echo_raw(termios, '\b');
                }
                return true;
            }
            if (extended && echo && is(termios, Cc::reprint, value))
            {
                echo_char(termios, value);
                echo_raw(termios, '\n');
                settle_line();
                for (usize index = canon_head_; index != read_head_; ++index)
                {
                    echo_char(termios, at(index));
                }
                return true;
            }
            if (value == '\n')
            {
                return store(termios, '\n', true, drop_when_full, result, Echo::line);
            }
            if (is(termios, Cc::eof, value))
            {
                return store(termios, 0, true, drop_when_full, result, Echo::none); // EOF mark, never copied.
            }
            if (is(termios, Cc::eol, value) || (extended && is(termios, Cc::eol2, value)))
            {
                return store(termios, value, true, drop_when_full, result, Echo::visible);
            }
        }
        return store(termios, value, false, drop_when_full, result, Echo::newline_raw);
    }

    std::array<u8, ReadCapacity> read_{};
    std::array<u8, ReadCapacity / 8> line_end_{};
    std::array<std::byte, EchoCapacity> echo_{};
    usize read_head_{}, read_tail_{}, canon_head_{};
    usize echo_head_{}, echo_size_{};
    std::array<u8, EchoCapacity> echo_effect_{};
    u32 column_{}, canon_column_{}, written_column_{}, written_canon_column_{};
    bool lnext_{}, output_stopped_{}, canon_mark_{}, echo_rebase_{}, line_disturbed_{};
    u64 revision_{}, received_{}, echo_written_{};
    u32 echo_discarded_{}, overruns_{};
};

} // namespace ok::tty
