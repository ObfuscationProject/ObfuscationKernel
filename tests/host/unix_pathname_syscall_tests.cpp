// Hosted real VFS/POSIX/syscall-marshaller model; no native trap execution.
#include "ok/user/unix_message.hpp"
#include "ok/user/unix_pathname.hpp"

#include <cstdio>
#include <cstdlib>
#include <new>
using namespace ok;

namespace
{
usize checks{};
#define CHECK(value)                                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(value))                                                                                                  \
        {                                                                                                              \
            std::fprintf(stderr, "UNIX_PATH_SYSCALL_FAIL line=%d: %s\n", __LINE__, #value);                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

struct Fixture
{
    fs::VirtualFileSystem vfs;
    sched::Scheduler scheduler;
    driver::ConsoleDriver console;
    posix::PosixService posix;
    std::array<u8, 1024> memory{};
    sched::ProcessId server{}, client{};
    bool fault_output{}, replace_input{}, replace_writable{};
    i32 replaced_fd{}, replacement{};

    Fixture()
    {
        CHECK(console.start());
        CHECK(posix.initialize(vfs, console, scheduler));
        auto context = arch::configured_arch_operations().make_user_context({1, 2, 0});
        auto first = scheduler.create_user_process("pathname-server", context);
        CHECK(first);
        server = first.value();
        auto second = scheduler.create_user_process("pathname-client", context);
        CHECK(second);
        client = second.value();
        CHECK(posix.activate(server));
        CHECK(posix.set_identity(1000, 1001));
        static_cast<void>(posix.umask(0));
    }

    ~Fixture()
    {
        CHECK(scheduler.drain_all_resources());
        CHECK(!scheduler.unix_endpoint_count());
    }

    u16 id(i32 fd)
    {
        return scheduler.find(posix.getpid())->fd_table().entry(fd)->description;
    }

    Status input(u64 address, std::span<u8> bytes)
    {
        if (address > memory.size() || bytes.size() > memory.size() - address)
        {
            return Status::fault();
        }
        for (usize i = 0; i < bytes.size(); ++i)
        {
            bytes[i] = memory[address + i];
        }
        if (replace_input)
        {
            replace_input = false;
            CHECK(posix.close(replaced_fd));
            auto fresh = posix.unix_socket(posix::o_NONBLOCK);
            CHECK(fresh);
            replacement = fresh.value();
        }
        return {};
    }

    Status output(u64 address, std::span<const u8> bytes)
    {
        if (fault_output && address == 200)
        {
            return Status::fault();
        }
        if (address > memory.size() || bytes.size() > memory.size() - address)
        {
            return Status::fault();
        }
        for (usize i = 0; i < bytes.size(); ++i)
        {
            memory[address + i] = bytes[i];
        }
        return {};
    }

    bool writable(u64 address, usize size)
    {
        if (replace_writable)
        {
            replace_writable = false;
            CHECK(posix.close(replaced_fd));
            auto fresh = posix.unix_socket(posix::o_NONBLOCK);
            CHECK(fresh);
            replacement = fresh.value();
        }
        return address <= memory.size() && size <= memory.size() - address;
    }
};

template <abi::linux_user::Profile Profile, bool Native = false>
void model()
{
    using C = abi::linux_user::UnixPathCodec<Profile, Native>;
    using Call = abi::linux_user::UnixPathCall;
    alignas(Fixture) static std::array<std::byte, sizeof(Fixture)> storage{};
    auto& f = *::new (storage.data()) Fixture;
    auto call = [&](Call operation, std::array<u64, 6> arguments)
    {
        return user::native::unix_pathname<Profile, Native>(
            f.posix,
            f.scheduler,
            *f.scheduler.find(f.posix.getpid()),
            operation,
            arguments,
            [](std::array<u64, 6> copied) -> Result<std::array<u64, 6>> { return copied; },
            [&](u64 address, std::span<u8> bytes) { return f.input(address, bytes); },
            [&](u64 address, std::span<const u8> bytes) { return f.output(address, bytes); },
            [&](u64 address, usize size) { return f.writable(address, size); }
        );
    };
    constexpr std::string_view path = "/tmp/profile.sock";
    C::store(std::span<u8>{f.memory}.subspan(100, 2), 1);
    for (usize i = 0; i < path.size(); ++i)
    {
        f.memory[102 + i] = static_cast<u8>(path[i]);
    }
    f.memory[102 + path.size()] = 0;
    const auto length = path.size() + 3;
    const auto listener = call(Call::socket, {1, C::stream | C::nonblock | C::cloexec, 0});
    CHECK(listener >= 0);
    CHECK(call(Call::bind, {static_cast<u64>(listener), 100, length}) == 0);
    auto metadata = f.posix.stat(path);
    CHECK(
        metadata && metadata.value().type == fs::NodeType::socket && metadata.value().mode == (fs::mode_socket | 0777)
    );
    CHECK(!f.posix.open(path, posix::o_RDONLY));
    CHECK(call(Call::listen, {static_cast<u64>(listener), 2}) == 0);
    CHECK(f.posix.set_identity(2000, 2001));
    CHECK(f.posix.activate(f.client));
    CHECK(f.posix.set_identity(3000, 3001));
    const auto client = call(Call::socket, {1, C::stream | C::nonblock, 0});
    CHECK(client >= 0);
    CHECK(call(Call::connect, {static_cast<u64>(client), 100, length}) == 0);
    CHECK(f.posix.set_identity(4000, 4001));
    C::store(std::span<u8>{f.memory}.subspan(300, 4), 12);
    CHECK(call(Call::getsockopt, {static_cast<u64>(client), C::sol_socket, C::peercred, 400, 300}) == 0);
    CHECK(C::load(std::span<const u8>{f.memory}.subspan(400, 4)) == f.server);
    CHECK(C::load(std::span<const u8>{f.memory}.subspan(404, 4)) == 1000);
    CHECK(C::load(std::span<const u8>{f.memory}.subspan(408, 4)) == 1001);
    const std::array payload{std::byte{'p'}};
    const std::array<i32, 1> rights{static_cast<i32>(client)};
    CHECK(f.posix.send_unix_rights(static_cast<i32>(client), payload, rights));
    CHECK(f.posix.activate(f.server));
    auto preview = f.posix.prepare_unix_accept(f.id(static_cast<i32>(listener)));
    CHECK(preview);
    const auto queued = preview.value().description();
    preview.value().cancel();
    C::store(std::span<u8>{f.memory}.subspan(300, 4), C::address_capacity);
    f.fault_output = true;
    CHECK(call(Call::accept4, {static_cast<u64>(listener), 200, 300, C::nonblock | C::cloexec}) == -14);
    auto retry = f.posix.prepare_unix_accept(f.id(static_cast<i32>(listener)));
    CHECK(retry);
    CHECK(retry.value().description() == queued);
    retry.value().cancel();
    f.fault_output = false;
    const auto accepted = call(Call::accept4, {static_cast<u64>(listener), 200, 300, C::nonblock | C::cloexec});
    CHECK(accepted >= 0);
    CHECK(f.id(static_cast<i32>(accepted)) == queued);
    CHECK(f.posix.fcntl(static_cast<i32>(accepted), posix::f_GETFD, 0).value() == posix::fd_CLOEXEC);
    C::store(std::span<u8>{f.memory}.subspan(300, 4), 12);
    CHECK(call(Call::getsockopt, {static_cast<u64>(accepted), C::sol_socket, C::peercred, 400, 300}) == 0);
    CHECK(C::load(std::span<const u8>{f.memory}.subspan(400, 4)) == f.client);
    CHECK(C::load(std::span<const u8>{f.memory}.subspan(404, 4)) == 3000);
    CHECK(C::load(std::span<const u8>{f.memory}.subspan(408, 4)) == 3001);
    CHECK(f.posix.close(static_cast<i32>(accepted)));
    CHECK(f.posix.close(static_cast<i32>(listener)));
    // The original pin prevents a copy callback from binding a replacement fd.
    const auto original = call(Call::socket, {1, C::stream | C::nonblock, 0});
    CHECK(original >= 0);
    f.replaced_fd = static_cast<i32>(original);
    f.replace_input = true;
    CHECK(call(Call::bind, {static_cast<u64>(original), 100, length}) == -9);
    CHECK(f.replacement == original);
    CHECK(f.posix.close(f.replacement));
    // A preflight callback may replace an fd too. It must fail before output.
    const auto preflight = call(Call::socket, {1, C::stream | C::nonblock, 0});
    CHECK(preflight >= 0);
    f.replaced_fd = static_cast<i32>(preflight);
    f.replace_writable = true;
    C::store(std::span<u8>{f.memory}.subspan(300, 4), 4);
    for (usize i = 400; i < 404; ++i)
    {
        f.memory[i] = 0xaa;
    }
    CHECK(call(Call::getsockopt, {static_cast<u64>(preflight), C::sol_socket, C::so_type, 400, 300}) == -9);
    CHECK(f.replacement == preflight);
    for (usize i = 400; i < 404; ++i)
    {
        CHECK(f.memory[i] == 0xaa);
    }
    CHECK(f.posix.close(f.replacement));
    CHECK(f.posix.activate(f.client));
    CHECK(f.posix.close(static_cast<i32>(client)));
    CHECK(f.posix.activate(f.server));
    CHECK(f.posix.set_identity(1000, 1001));
    CHECK(f.posix.unlink(path));
    auto word = [&](usize at, u32 value) { C::store(std::span<u8>{f.memory}.subspan(at, 4), value); };
    auto load = [&](usize at) { return C::load(std::span<const u8>{f.memory}.subspan(at, 4)); };
    auto socket = [&]()
    {
        auto fd = call(Call::socket, {1, C::stream, 0});
        CHECK(fd >= 0);
        return static_cast<u64>(fd);
    };
    if constexpr (Native)
    {
        CHECK(call(Call::socket, {1, C::datagram | C::nonblock}) == -95); // Native Unix sockets are streams.
    }
    else
    {
        using M = abi::linux_user::UnixMessageCodec<Profile>;
        const auto make = [&]()
        {
            const auto fd = call(Call::socket, {1, C::datagram | C::nonblock});
            CHECK(fd >= 0);
            return static_cast<u64>(fd);
        };
        const auto rx = make(), tx = make();
        CHECK(call(Call::bind, {rx, 100, length}) == 0);
        C::store(std::span<u8>{f.memory}.subspan(150, 2), 1);
        f.memory[152] = 0;
        f.memory[153] = 'x';
        CHECK(call(Call::bind, {tx, 150, 4}) == 0);
        CHECK(call(Call::sendto, {tx, 100, 6, 0, 100, length}) == 6);
        CHECK(call(Call::connect, {tx, 100, length}) == 0);
        CHECK(call(Call::sendto, {tx, 0, 0}) == 0);
        word(300, 3);
        CHECK(call(Call::recvfrom, {rx, 400, 2, 0x22, 200, 300}) == 6 && load(300) == 4);
        word(300, 110);
        CHECK(call(Call::recvfrom, {rx, 400, 2, 0, 200, 300}) == 2 && f.memory[203] == 'x');
        CHECK(f.posix.ready_events(rx, posix::ReadyEvents::readable).value().events == posix::ReadyEvents::readable);
        CHECK(call(Call::recvfrom, {rx, 400, 32}) == 0);
        CHECK(call(Call::recvfrom, {rx, 400, 32}) == -11);
        CHECK(call(Call::sendto, {tx, 100, 1}) == 1);
        CHECK(call(Call::recvfrom, {rx, f.memory.size() - 1, 32}) == 1 && f.memory.back() == f.memory[100]);
        CHECK(call(Call::sendto, {tx, 100, sched::pipe_capacity + 1}) == -90);
        for (usize i = 0; i < sched::max_unix_records; ++i)
        {
            CHECK(call(Call::sendto, {tx, 100, 1}) == 1);
        }
        CHECK(call(Call::sendto, {tx, 100, 1}) == -11);
        for (usize i = 0; i < sched::max_unix_records; ++i)
        {
            CHECK(call(Call::recvfrom, {rx, 400, 20}) == 1);
        }
        auto msg = [&](bool receive)
        {
            return user::native::unix_message<Profile>(
                f.posix,
                receive,
                receive ? rx : tx,
                500,
                receive ? M::cmsg_cloexec : 0,
                [&](u64 a, std::span<u8> b) { return f.input(a, b); },
                [&](u64 a, std::span<const u8> b) { return f.output(a, b); },
                [&](u64 a, usize n) { return f.writable(a, n); },
                []() -> Result<sched::UnixName> { return Status::not_found(); }
            );
        };
        auto store = [&](usize at, u64 value) { C::store(std::span<u8>{f.memory}.subspan(at, M::word_bytes), value); };
        store(500, 100);
        word(500 + M::name_length_offset, length);
        store(500 + M::vectors_offset, 600);
        store(500 + M::vector_count_offset, 1);
        store(600, 100);
        store(600 + M::word_bytes, 7);
        store(500 + M::control_offset, 700);
        store(500 + M::control_length_offset, M::cmsg_header_bytes + 4);
        store(700, M::cmsg_header_bytes + 4);
        word(700 + M::word_bytes, M::socket_level);
        word(704 + M::word_bytes, 1);
        word(700 + M::cmsg_header_bytes, tx);
        CHECK(msg(false) == 7);
        store(500, 200);
        store(600, 400);
        store(600 + M::word_bytes, 3);
        f.fault_output = true;
        CHECK(msg(true) == -14);
        f.fault_output = false;
        CHECK(msg(true) == 3 && (load(500 + M::flags_offset) & 0x20));
        CHECK(load(500 + M::name_length_offset) == 4 && f.memory[203] == 'x');
        const auto passed = static_cast<i32>(load(700 + M::cmsg_header_bytes));
        CHECK(passed != static_cast<i32>(tx) && f.id(passed) == f.id(tx));
        CHECK(f.scheduler.find(f.server)->fd_table().entry(passed)->close_on_exec);
        CHECK(f.posix.close(passed));
        CHECK(f.posix.close(rx));
        CHECK(call(Call::sendto, {tx, 100, 1, 0, 100, length}) == -111);
        CHECK(f.posix.unlink(path));
        const auto fresh = make();
        CHECK(call(Call::bind, {fresh, 100, length}) == 0);
        CHECK(call(Call::sendto, {tx, 100, 1}) == -111);
        CHECK(call(Call::sendto, {tx, 100, 1}) == -107);
        store(500, 0);
        store(500 + M::control_length_offset, 0);
        f.replaced_fd = static_cast<i32>(tx);
        f.replace_input = true;
        CHECK(msg(false) == -9 && f.replacement == static_cast<i32>(tx));
        CHECK(f.posix.close(fresh) && f.posix.close(f.replacement) && f.posix.unlink(path));
    }
    auto automatic = socket();
    constexpr bool mips =
        !Native && (Profile == abi::linux_user::Profile::mips || Profile == abi::linux_user::Profile::mips64);
    for (const auto option : {mips ? 0x1028u : 38u, mips ? 0x1029u : 39u})
    {
        const auto expected = option & 1u;
        std::array<u64, 6> args{automatic, mips ? 0xffffu : 1u, option, 400, 300};
        word(300, 8);
        word(400, ~0u);
        CHECK(call(Call::getsockopt, args) == 0 && load(300) == 4 && load(400) == expected);
        if constexpr (!Native && abi::linux_user::SocketPairCodec<Profile>::numbers.legacy_socketcall)
        {
            for (usize index = 0; index < 5; ++index)
            {
                word(500 + index * 4, args[index]);
            }
            auto copied = C::socketcall_options(std::span<u8>{f.memory}.subspan(500, 20));
            CHECK(copied && copied.value() == args);
            word(400, ~0u);
            CHECK(call(Call::getsockopt, copied.value()) == 0 && load(400) == expected);
        }
    }
    CHECK(call(Call::bind, {automatic, 100, 2}) == 0);
    word(300, 110);
    CHECK(call(Call::getsockname, {automatic, 200, 300}) == 0 && load(300) == 8 && !f.memory[202]);
    CHECK(f.posix.close(automatic));
    auto l = socket(), c = socket();
    f.memory[102] = 0;
    f.memory[103] = 'a';
    f.memory[104] = 0;
    f.memory[105] = 'b';
    CHECK(call(Call::bind, {l, 100, 6}) == 0);
    CHECK(call(Call::bind, {c, 100, 6}) == -98);
    CHECK(call(Call::getpeername, {l, 200, 300}) == -107);
    CHECK(call(Call::listen, {l, 1}) == 0);
    CHECK(call(Call::connect, {c, 100, 5}) == -111);
    CHECK(call(Call::bind, {c, 100, 5}) == 0);
    CHECK(call(Call::connect, {c, 100, 6}) == 0);
    word(300, 3);
    CHECK(call(Call::getsockname, {l, 200, 300}) == 0 && load(300) == 6 && !f.memory[202]);
    word(300, 110);
    CHECK(call(Call::getpeername, {c, 200, 300}) == 0 && load(300) == 6 && f.memory[205] == 'b');
    auto child = call(Call::accept, {l, 200, 300});
    CHECK(child >= 0 && load(300) == 5 && f.memory[203] == 'a');
    CHECK(f.posix.close(l));
    auto again = socket();
    CHECK(call(Call::bind, {again, 100, 6}) == 0);
    CHECK(f.posix.close(again));
    for (auto option : {C::sndbuf, C::rcvbuf, C::passcred})
    {
        word(400, 8192);
        CHECK(call(Call::setsockopt, {c, C::sol_socket, option, 400, 3}) == -22);
        CHECK(call(Call::setsockopt, {c, C::sol_socket, option, 400, 4}) == 0);
        word(300, 12);
        CHECK(call(Call::getsockopt, {c, C::sol_socket, option, 400, 300}) == 0 && load(300) == 4);
        CHECK(load(400) == (option == C::passcred ? 1 : 16384));
    }
    CHECK(call(Call::setsockopt, {c, C::sol_socket, C::so_type, 400, 4}) == -92);
    CHECK(call(Call::getsockopt, {c, C::sol_socket, 9999, 400, 300}) == -92);
    word(300, 0xffffffff);
    CHECK(call(Call::getsockopt, {c, C::sol_socket, C::so_error, 400, 300}) == -22);
    CHECK(call(Call::shutdown, {c, 3}) == -22);
    CHECK(f.posix.write(c, payload).value() == 1);
    CHECK(call(Call::shutdown, {c, 1}) == 0);
    CHECK(f.posix.write(c, payload).status().code() == StatusCode::broken_pipe);
    std::array<std::byte, 1> out{};
    CHECK(f.posix.read(child, out).value() == 1 && out == payload);
    CHECK(f.posix.read(child, out).value() == 0);
    CHECK(f.posix.write(child, payload).value() == 1);
    CHECK(call(Call::shutdown, {c, 0}) == 0);
    CHECK(f.posix.write(child, payload).status().code() == StatusCode::broken_pipe);
    CHECK(call(Call::shutdown, {c, 2}) == 0);
    CHECK(f.posix.close(c) && f.posix.close(child));
    f.~Fixture();
}
} // namespace

int main()
{
    using P = abi::linux_user::Profile;
    model<P::i386>();
    model<P::x86_64>();
    model<P::aarch64>();
    model<P::arm32>();
    model<P::rv64>();
    model<P::rv32>();
    model<P::loongarch64>();
    model<P::mips>();
    model<P::mips64>();
    model<P::ppc>();
    model<P::x86_64, true>();
    model<P::mips, true>();
    model<P::mips64, true>();
    std::printf("UNIX_PATH_SYSCALL_MODEL profiles=10 native=3 checks=%zu pass=1\n", checks);
}
