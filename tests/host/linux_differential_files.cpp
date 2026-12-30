#include "linux_differential_common.hpp"

#include <sys/file.h>

namespace differential
{
namespace
{
void file_setup(Side& s)
{
    s.call(SYS_umask, 0022);
    s.file = s.call(SYS_openat, AT_FDCWD, s.path("regular"), O_CREAT | O_EXCL | O_RDWR, 0666);
    s.a = s.call(SYS_openat, AT_FDCWD, s.path("regular"), O_RDWR);
    s.alias = s.call(SYS_dup, s.file);
    s.b = s.call(SYS_openat, AT_FDCWD, s.path("target"), O_CREAT | O_EXCL | O_RDWR, 0600);
    require(s.file >= 0 && s.alias >= 0 && s.a >= 0 && s.b >= 0, "regular files");
    s.fill(17, 49);
    require(s.call(SYS_write, s.file, s.base + 1024, 17) == 17, "seed file");
    s.cleanup = [](Side& side)
    {
        side.call(SYS_umask, 0022);
        for (auto name : {"regular", "target"})
        {
            auto r = side.call(SYS_unlinkat, AT_FDCWD, side.path(name), 0);
            require(!r || (side.ep >= 0 && r == -ENOENT), "remove regular file");
        }
    };
}

void status(Side& s, Observation& out, int fd)
{
    auto flags = s.call(SYS_fcntl, fd, F_GETFL);
    out.push_back({"status flags", flags < 0 ? flags : flags & ~0100000L}); // Linux x86_64 forces O_LARGEFILE.
    out.push_back({"descriptor flags", s.call(SYS_fcntl, fd, F_GETFD)});
    out.push_back({"position", s.call(SYS_lseek, fd, 0, SEEK_CUR)});
}

void contents(Side& s, Observation& out, int fd)
{
    auto r = s.call(SYS_fstat, fd, s.base + 256);
    out.push_back({"stat", r});
    if (!r)
    {
        auto st = s.get<struct stat>(256);
        out.push_back({"size", st.st_size});
        out.push_back({"mode", st.st_mode});
    }
    r = s.call(SYS_pread64, fd, s.base + 1024, 4096, 0);
    out.push_back({"contents", r});
    s.payload(out, r);
}

Observation io(Side& s, Step op)
{
    Observation out;
    const auto [name, n, at, which] = op;
    const int fd = which == 1 ? s.alias : which == 2 ? s.a : s.file;
    long r;
    if (name == "dup" || name == "dup3" || name == "F_DUPFD")
    {
        int copy = name == "dup"    ? s.call(SYS_dup, fd)
                   : name == "dup3" ? s.call(SYS_dup3, fd, s.alias, n)
                                    : s.call(SYS_fcntl, fd, F_DUPFD, 12);
        r = copy < 0 ? copy : 0;
        if (copy >= 0)
        {
            if (name != "dup3")
            {
                if (name == "F_DUPFD")
                {
                    out.push_back({"lower bound", copy >= 12});
                }
                s.close(s.alias);
            }
            s.alias = copy;
        }
    }
    else if (name == "setfl")
    {
        r = s.call(SYS_fcntl, fd, F_SETFL, n);
    }
    else if (name == "seek")
    {
        r = s.call(SYS_lseek, fd, n, at);
    }
    else if (name == "truncate")
    {
        r = s.call(SYS_ftruncate, fd, n);
    }
    else if (name == "allocate")
    {
        require(!s.call(SYS_fstat, s.file, s.base + 256), "allocation extent");
        auto size = s.get<struct stat>(256).st_size;
        r = s.call(SYS_fallocate, s.file, which, at, n);
        // No committed page remains after truncation to zero. KEEP_SIZE
        // cannot reserve a new one on this shared RAM provider.
        if (n && which == FALLOC_FL_KEEP_SIZE && !size)
        {
            require(s.model ? r == -EOPNOTSUPP : !r || r == -EOPNOTSUPP, "keep size without backing pages");
            r = 0;
        }
    }
    else if (name == "copy" || name == "sendfile")
    {
        auto src = s.put(64, long(at)), dst = s.put(80, long(at / 2));
        r = name == "copy"
                ? s.call(SYS_copy_file_range, s.file, which & 1 ? src : 0, s.b, which & 2 ? dst : 0, n, which >> 2)
                : s.call(SYS_sendfile, s.b, s.file, which & 1 ? src : 0, n);
        out.push_back({"source offset", s.get<long>(64)});
        out.push_back({"destination offset", s.get<long>(80)});
    }
    else
    {
        bool vector = name == "readv" || name == "preadv" || name == "pwritev" || name == "writev";
        bool write = name.find("write") != name.npos;
        bool placed = name.starts_with("p");
        if (write)
        {
            s.fill(n, at + 17);
        }
        auto data = s.base + 1024;
        if (vector)
        {
            size_t split = n / 2;
            s.put(0, iovec{reinterpret_cast<void*>(data), split});
            s.put(16, iovec{reinterpret_cast<void*>(data + split), size_t(n) - split});
            int call = write ? (placed ? SYS_pwritev : SYS_writev) : (placed ? SYS_preadv : SYS_readv);
            r = s.call(call, fd, s.base, 2, at, 0);
        }
        else
        {
            int call = write ? (placed ? SYS_pwrite64 : SYS_write) : (placed ? SYS_pread64 : SYS_read);
            r = s.call(call, fd, data, n, at);
        }
        if (!write)
        {
            s.payload(out, r);
        }
    }
    out.insert(out.begin(), {name, r});
    for (int descriptor : {s.file, s.alias, s.a, s.b})
    {
        status(s, out, descriptor);
    }
    contents(s, out, s.file);
    contents(s, out, s.b);
    return out;
}

// Do not compare host extent allocation. Even a filesystem without hole
// reporting may treat the entire file as data. The model documents EINVAL.
void extents(const LinuxModel& model, int pos)
{
    for (auto target : {static_cast<const LinuxModel*>(nullptr), &model})
    {
        Side s(target);
        file_setup(s);
        require(s.call(SYS_pwrite64, s.file, s.path("x"), 1, 16384) == 1, "sparse tail");
        // ZERO_RANGE depends on the backing store. The shared RAM store
        // cannot reserve unwritten extents. Check the data on both paths.
        char expected = char((49 + 16 * 31) % 251);
        for (int keep : {FALLOC_FL_KEEP_SIZE, 0})
        {
            auto r = s.call(SYS_fallocate, s.file, FALLOC_FL_ZERO_RANGE | keep, 16, 32);
            require(target ? r == -EOPNOTSUPP : !r || r == -EOPNOTSUPP, "shared zero range");
            if (!r)
            {
                expected = 0;
            }
            require(s.call(SYS_pread64, s.file, s.base, 1, 16) == 1 && s.memory[0] == expected, "zero range byte");
        }
        require(
            s.call(SYS_pread64, s.file, s.base, 4096, 8192) == 4096
                && std::all_of(s.memory, s.memory + 4096, [](char c) { return !c; }),
            "sparse page"
        );
        for (int whence : {SEEK_DATA, SEEK_HOLE})
        {
            auto before = s.call(SYS_lseek, s.alias, 0, SEEK_CUR);
            auto r = s.call(SYS_lseek, s.file, pos, whence);
            require(
                target ? r == -EINVAL
                       : r == -EINVAL
                             || (pos >= 16385 ? r == -ENXIO : r >= pos && r <= (whence == SEEK_HOLE ? 16385 : 16384)),
                "extent seek"
            );
            require(s.call(SYS_lseek, s.alias, 0, SEEK_CUR) == (r < 0 ? before : r), "extent seek offset");
        }
    }
}

// One nonblocking syscall in a short-lived child. Exit also tests lock cleanup.
long child_lock(Side& s, int number, int fd, int cmd, Word ptr)
{
    if (s.model)
    {
        return s.model->fork_call(number, {Word(fd), Word(cmd), ptr});
    }
    auto pid = ::fork();
    require(pid >= 0, "lock fork");
    if (!pid)
    {
        long result = s.call(number, fd, cmd, ptr);
        ::_exit(int(-result));
    }
    int value{};
    require(::waitpid(pid, &value, 0) == pid && WIFEXITED(value), "lock wait");
    return -WEXITSTATUS(value);
}

Observation lock(Side& s, Step op)
{
    Observation out;
    int fd = op.arg % 3 == 0 ? s.file : op.arg % 3 == 1 ? s.alias : s.a;
    auto invoke = [&](int number, int cmd, Word ptr)
    { return op.arg >= 3 ? child_lock(s, number, fd, cmd, ptr) : s.call(number, fd, cmd, ptr); };
    if (op.name == "flock")
    {
        out.push_back({op.name, invoke(SYS_flock, op.flags | LOCK_NB, 0)});
    }
    else if (op.name == "replace")
    {
        out.push_back({op.name, s.call(SYS_dup3, s.file, s.alias, 0) == s.alias});
    }
    else
    {
        struct flock record{};
        record.l_type = op.flags;
        record.l_whence = SEEK_SET;
        record.l_start = op.options;
        record.l_len = 4;
        out.push_back({op.name, invoke(SYS_fcntl, op.name == "ofd" ? F_OFD_SETLK : F_SETLK, s.put(0, record))});
    }
    // Probe with a read lock so there is at most one possible conflicting owner.
    for (int cmd : {F_GETLK, F_OFD_GETLK})
    {
        for (int start : {0, 2, 4, 6})
        {
            struct flock query{};
            query.l_type = F_RDLCK;
            query.l_start = start;
            query.l_len = 1;
            auto result = s.call(SYS_fcntl, s.a, cmd, s.put(0, query));
            out.push_back({"getlk", result});
            if (result)
            {
                continue;
            }
            auto reply = s.get<struct flock>(0);
            out.push_back({"lock type", reply.l_type});
            if (reply.l_type != F_UNLCK)
            {
                out.push_back({"lock offset", reply.l_start});
                out.push_back({"lock length", reply.l_len});
                out.push_back({"owner", reply.l_pid == -1 ? -1 : reply.l_pid == s.call(SYS_getpid)});
            }
        }
    }
    return out;
}

void directory_setup(Side& s)
{
    file_setup(s);
    s.ep = s.call(SYS_openat, AT_FDCWD, s.path("."), O_RDONLY | O_DIRECTORY);
    require(s.ep >= 0 && !s.call(SYS_symlinkat, s.path("regular"), s.ep, s.path("sym", 64)), "directory fixture");
    auto previous = s.cleanup;
    s.cleanup = [previous](Side& side)
    {
        for (auto name : {"sym", "new", "hard"})
        {
            side.call(SYS_unlinkat, side.ep, side.path(name), 0);
        }
        side.call(SYS_unlinkat, side.ep, side.path("sub"), AT_REMOVEDIR);
        previous(side);
    };
}

void entries(Side& s, Observation& out)
{
    // Resume an interrupted scan after the mutation. Linux leaves the set
    // of returned names unspecified, but still returns a valid batch or EOF.
    auto batch = s.call(SYS_getdents64, s.ep, s.base + 1024, 48);
    out.push_back({"resume directory", batch < 0 ? batch : 0});
    for (long i = 0; i < batch;)
    {
        auto length = s.get<unsigned short>(1024 + i + 16);
        require(
            length >= 20 && i + length <= batch && std::memchr(s.memory + 1024 + i + 19, 0, length - 19),
            "resumed directory record"
        );
        i += length;
    }
    // Mutations invalidate directory cookies. Rewind the live descriptor and
    // compare complete sorted names, never inode numbers or directory order.
    out.push_back({"rewind", s.call(SYS_lseek, s.ep, 0, SEEK_SET)});
    std::vector<std::string> names;
    for (;;)
    {
        auto n = s.call(SYS_getdents64, s.ep, s.base + 1024, 48);
        if (n <= 0)
        {
            out.push_back({"getdents", n});
            break;
        }
        for (long i = 0; i < n;)
        {
            auto length = s.get<unsigned short>(1024 + i + 16);
            require(length >= 20 && i + length <= n && names.size() < 32, "directory record");
            const char* start = s.memory + 1024 + i + 19;
            require(std::memchr(start, 0, length - 19), "directory name");
            names.emplace_back(start);
            i += length;
        }
    }
    std::sort(names.begin(), names.end());
    for (auto& name : names)
    {
        out.push_back({"name length", long(name.size())});
        for (auto c : name)
        {
            out.push_back({"name", c});
        }
    }
    require(
        !s.call(SYS_lseek, s.ep, 0, SEEK_SET) && s.call(SYS_getdents64, s.ep, s.base + 1024, 48) > 0,
        "start directory batch"
    );
}

Observation directory(Side& s, Step op)
{
    const char* names[] = {"regular", "sym", "new", ".", ""};
    int dir = op.arg == 4 ? s.file : s.ep;
    auto path = s.path(names[op.arg]);
    Observation out;
    long r;
    if (op.name == "open")
    {
        int fd = s.call(SYS_openat, dir, path, op.flags, 0764);
        r = fd < 0 ? fd : 0;
        if (fd >= 0)
        {
            status(s, out, fd);
            auto result = s.call(SYS_fstat, fd, s.base + 256);
            out.push_back({"stat open", result});
            if (!result)
            {
                out.push_back({"type and mode", s.get<struct stat>(256).st_mode});
            }
            out.push_back({"pread open", s.call(SYS_pread64, fd, s.base + 1024, 1, 0)});
            s.close(fd);
        }
    }
    else if (op.name == "chmod")
    {
        r = s.call(SYS_chmod, path, op.options);
    }
    else if (op.name == "chmodat")
    {
        r = s.call(SYS_fchmodat, dir, path, op.options);
    }
    else if (op.name == "chmodat2")
    {
        r = s.call(SYS_fchmodat2, dir, path, op.options, op.flags);
    }
    else if (op.name == "chownat")
    {
        r = s.call(SYS_fchownat, dir, path, -1, -1, op.flags);
        // Even unchanged IDs require root under the checked ownership contract.
        if (!(op.flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) && (op.arg != 4 || (op.flags & AT_EMPTY_PATH)))
        {
            require(r == (s.model ? -EPERM : 0), "checked ownership policy");
            r = 0;
        }
    }
    else if (op.name == "access")
    {
        r = s.call(SYS_access, path, op.options);
    }
    else if (op.name == "accessat")
    {
        r = s.call(SYS_faccessat, dir, path, op.options);
    }
    else if (op.name == "accessat2")
    {
        r = s.call(SYS_faccessat2, dir, path, op.options, op.flags);
    }
    else if (op.name == "statat")
    {
        r = s.call(SYS_newfstatat, dir, path, s.base + 256, op.flags);
        if (!r)
        {
            out.push_back({"statat mode", s.get<struct stat>(256).st_mode});
        }
    }
    else if (op.name == "statx")
    {
        r = s.call(SYS_statx, dir, path, op.flags, STATX_BASIC_STATS, s.base + 256);
        if (!r)
        {
            out.push_back({"statx mode", s.get<struct statx>(256).stx_mode});
        }
    }
    else if (op.name == "renameat")
    {
        r = s.call(SYS_renameat, dir, path, s.ep, s.path("new", 128));
    }
    else if (op.name == "mknodat")
    {
        r = s.call(SYS_mknodat, dir, path, S_IFREG | op.options, 0);
    }
    else if (op.name == "umask")
    {
        r = s.call(SYS_umask, op.flags);
    }
    else if (op.name == "linkat")
    {
        r = s.call(SYS_linkat, dir, path, s.ep, s.path("hard", 128), op.flags);
    }
    else if (op.name == "readlinkat")
    {
        r = s.call(SYS_readlinkat, dir, path, s.base + 1024, op.options);
        s.payload(out, r);
    }
    else if (op.name == "mkdirat")
    {
        r = s.call(SYS_mkdirat, s.ep, s.path("sub"), 0755);
    }
    else if (op.name == "rmdir")
    {
        r = s.call(SYS_unlinkat, s.ep, s.path("sub"), AT_REMOVEDIR);
    }
    else
    {
        r = s.call(SYS_unlinkat, dir, path, op.flags);
    }
    out.insert(out.begin(), {op.name, r});
    for (auto file : {"hard", "new", "sub", "regular"})
    {
        auto result = s.call(SYS_newfstatat, s.ep, s.path(file), s.base + 256, AT_SYMLINK_NOFOLLOW);
        out.push_back({file, result});
        if (!result)
        {
            auto st = s.get<struct stat>(256);
            out.push_back({"mode", st.st_mode});
            if (!S_ISDIR(st.st_mode))
            {
                out.push_back({"links", long(st.st_nlink)});
            }
        }
    }
    contents(s, out, s.file);
    entries(s, out);
    return out;
}
} // namespace

void files(const LinuxModel& model, unsigned count)
{
    Random rng{std::mt19937(0xa607)};
    Sequence matrix;
    for (int flags : {0, AT_EMPTY_PATH, AT_SYMLINK_NOFOLLOW, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW})
    {
        const int name = flags & AT_EMPTY_PATH ? 4 : 1;
        for (int extra : {0, AT_EACCESS})
        {
            matrix.push_back({"accessat2", name, flags | extra, R_OK | W_OK});
        }
        for (int extra : {0, AT_NO_AUTOMOUNT})
        {
            matrix.push_back({"statat", name, flags | extra});
            for (int sync : {0, AT_STATX_FORCE_SYNC, AT_STATX_DONT_SYNC, AT_STATX_SYNC_TYPE})
            {
                matrix.push_back({"statx", name, flags | extra | sync});
            }
        }
        matrix.push_back({"chownat", name, flags});
        matrix.push_back({"chmodat2", name, flags, 0640});
    }
    compare(model, "at flag combinations", matrix, directory_setup, directory);
    Sequence opens;
    constexpr int bits[] = {O_APPEND, O_TRUNC, O_EXCL, O_DIRECTORY, O_NOFOLLOW, O_PATH};
    for (unsigned mask = 0; mask < (1u << std::size(bits)); ++mask)
    {
        int flags = O_RDWR;
        for (unsigned j = 0; j < std::size(bits); ++j)
        {
            if (mask & (1u << j))
            {
                flags |= bits[j];
            }
        }
        opens.push_back({"open", 0, flags});
        opens.push_back({"open", 1, flags});
        opens.push_back({"open", 2, flags | O_CREAT});
        opens.push_back({"unlink", 2});
    }
    compare(model, "regular symlink and create flag combinations", opens, directory_setup, directory);
    // EXCHANGE and WHITEOUT are explicitly disabled on these model providers.
    // Use a missing source so a probe cannot create a device on the host.
    for (int flags = 0; flags < 8; ++flags)
    {
        for (auto target : {static_cast<const LinuxModel*>(nullptr), &model})
        {
            Side s(target);
            auto r = s.call(SYS_renameat2, AT_FDCWD, s.path("absent"), AT_FDCWD, s.path("also-absent", 64), flags);
            bool disabled = flags & (RENAME_EXCHANGE | RENAME_WHITEOUT);
            bool invalid = (flags & RENAME_EXCHANGE) && (flags & ~RENAME_EXCHANGE);
            require(r == ((target ? disabled : invalid) ? -EINVAL : -ENOENT), "renameat2 flag policy");
        }
    }
    compare(
        model,
        "scan across creation and deletion",
        {{"umask", 0, 0027}, {"mknodat", 2, 0, 0666}, {"unlink", 2}, {"mkdirat"}, {"rmdir"}},
        directory_setup,
        directory
    );
    compare(
        model,
        "no-follow symlink mode",
        {{"chmodat2", 1, AT_SYMLINK_NOFOLLOW, 0600}, {"statat", 1, AT_SYMLINK_NOFOLLOW}},
        directory_setup,
        directory
    );
    compare(
        model,
        "directory required on final symlink",
        {{"open", 1, O_NOFOLLOW | O_DIRECTORY}},
        directory_setup,
        directory
    );
    compare(
        model,
        "link retained descriptor",
        {{"renameat", 0}, {"open", 0, O_CREAT | O_RDWR}, {"linkat", 4, AT_EMPTY_PATH | AT_SYMLINK_FOLLOW}},
        directory_setup,
        directory
    );
    compare(
        model,
        "unlinked descriptor cannot be rescued",
        {{"renameat", 0}, {"open", 0, O_CREAT | O_RDWR}, {"unlink", 2}, {"linkat", 4, AT_EMPTY_PATH}},
        directory_setup,
        directory
    );
    compare(
        model,
        "duplicate position transitions",
        {{"dup"},
         {"read", 3, 0, 1},
         {"dup3", O_CLOEXEC},
         {"write", 2, 0, 1},
         {"F_DUPFD"},
         {"readv", 17, 0, 1},
         {"pread", 1, 17},
         {"preadv", 2, 18}},
        file_setup,
        io
    );
    compare(
        model,
        "append and shared position",
        {{"setfl", O_APPEND},
         {"pwrite", 4, 2, 1},
         {"seek", 15},
         {"readv", 12},
         {"preadv", 8, 18},
         {"pwrite", 3, 99, 2}},
        file_setup,
        io
    );
    compare(
        model,
        "sparse truncate and transfer",
        {{"pwrite", 2, 90},
         {"allocate", 9, 12, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE},
         {"copy", 32, 7, 3},
         {"sendfile", 100},
         {"truncate", 5},
         {"truncate", 98}},
        file_setup,
        io
    );
    compare(
        model,
        "keep size after truncate",
        {{"truncate", 0}, {"allocate", 8, 15, FALLOC_FL_KEEP_SIZE}},
        file_setup,
        io
    );
    compare(
        model,
        "forked advisory owners",
        {{"flock", 0, LOCK_EX},
         {"flock", 5, LOCK_SH},
         {"flock", 4, LOCK_UN},
         {"posix", 1, F_WRLCK},
         {"ofd", 4, F_RDLCK},
         {"replace"},
         {"ofd", 1, F_WRLCK},
         {"posix", 5, F_WRLCK}},
        file_setup,
        lock
    );
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence seq, locks, paths;
        for (int j = 0; j < 16; ++j)
        {
            int n = rng.pick({0, 1, 3, 8, 17, 31}), at = rng.pick({0, 1, 15, 16, 17, 18, 127, 513}), which = rng(3);
            switch (rng(12))
            {
                case 0:
                    seq.push_back({"seek", rng.pick({-1, 0, 1, 16, 17, 18, 32}), int(rng(3)), which});
                    break;
                case 1:
                    seq.push_back(
                        {"allocate",
                         n,
                         at,
                         rng.pick({0, FALLOC_FL_KEEP_SIZE, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE})}
                    );
                    break;
                case 2:
                    seq.push_back({"truncate", at});
                    break;
                case 3:
                    seq.push_back(
                        {rng.pick({"dup", "dup3", "F_DUPFD"}), rng.pick({0, O_CLOEXEC}), 0, rng.pick({0, 2})}
                    );
                    break;
                case 4:
                    seq.push_back(
                        {"setfl",
                         rng.pick({0, O_APPEND, O_NONBLOCK, O_APPEND | O_NONBLOCK, O_TRUNC | O_RDWR}),
                         0,
                         which}
                    );
                    break;
                case 5:
                    seq.push_back({rng.pick({"copy", "sendfile"}), n, at, int(rng(5))});
                    break;
                default:
                    seq.push_back(
                        {rng.pick({"write", "pwrite", "read", "pread", "readv", "preadv", "writev", "pwritev"}),
                         n,
                         at,
                         which}
                    );
            }
            int fd = rng(3) + (j == 5 ? 3 : 0);
            if (rng(3) == 0)
            {
                locks.push_back({"flock", fd, rng.pick({LOCK_EX, LOCK_SH, LOCK_UN})});
            }
            else
            {
                locks.push_back(
                    {rng.pick({"posix", "ofd"}), fd, rng.pick({F_RDLCK, F_WRLCK, F_UNLCK}), int(rng(3)) * 2}
                );
            }
            if (j == 9)
            {
                locks.push_back({"replace"});
            }
            int arg = rng.pick({0, 1, 4}), mode = rng.pick({0000, 0400, 0600, 0755});
            int flags = rng.pick({0, AT_SYMLINK_NOFOLLOW, AT_EMPTY_PATH, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, 8});
            switch (rng(14))
            {
                case 0:
                    paths.push_back({"umask", 0, rng.pick({0000, 0022, 0077, 0777})});
                    break;
                case 1:
                    paths.push_back({"chmodat2", arg, flags, mode});
                    break;
                case 2:
                    paths.push_back({rng.pick({"chmod", "chmodat"}), 0, 0, mode});
                    break;
                case 3:
                    paths.push_back({"chownat", arg, flags});
                    break;
                case 4:
                    paths.push_back({"statat", arg, flags | (rng(2) ? AT_NO_AUTOMOUNT : 0)});
                    break;
                case 5:
                    paths.push_back({"accessat2", arg, flags | (rng(2) ? AT_EACCESS : 0), int(rng(8))});
                    break;
                case 6:
                    paths.push_back({rng.pick({"access", "accessat"}), 0, 0, int(rng(8))});
                    break;
                case 7:
                    paths.push_back({"unlink", 2, rng.pick({0, AT_REMOVEDIR, 8})});
                    break;
                case 8:
                    paths.push_back({rng.pick({"mkdirat", "rmdir"})});
                    break;
                case 9:
                    paths.push_back(
                        {"linkat",
                         arg,
                         rng.pick({0, AT_EMPTY_PATH, AT_SYMLINK_FOLLOW, AT_EMPTY_PATH | AT_SYMLINK_FOLLOW})}
                    );
                    break;
                case 10:
                    paths.push_back({"readlinkat", 1, 0, rng.pick({1, 32})});
                    break;
                default:
                    int open = rng.pick({O_RDONLY, O_WRONLY, O_RDWR});
                    for (int bit : {O_APPEND, O_TRUNC, O_CREAT, O_EXCL, O_DIRECTORY, O_NOFOLLOW, O_CLOEXEC, O_PATH})
                    {
                        if (rng(2))
                        {
                            open |= bit;
                        }
                    }
                    paths.push_back({"open", int(rng(4)), open});
            }
        }
        compare(model, "file I/O", seq, file_setup, io);
        compare(model, "locks", locks, file_setup, lock);
        compare(model, "directory", paths, directory_setup, directory);
        extents(model, rng.pick({0, 17, 4096, 8192, 16384, 16385, 16386}));
    }
    std::printf("PASS regular files %u sequences (I/O, locks, directory, extent policy)\n", count * 4);
}
} // namespace differential
