/* PID 1 of the Linux ext4 round-trip guest (scripts/test_ext4_linux_roundtrip.py).
 *
 * Runs inside QEMU under a pinned distribution Linux kernel, never on the
 * host. Loads the virtio-blk and ext4 modules shipped in the initramfs,
 * mounts /dev/vda at /mnt and acts on okmode= from the kernel command line:
 *
 *   okmode=tree   print the tree, unmount
 *   okmode=write  print the tree, apply the Linux workload, sync, print the
 *                 tree again, unmount
 *   okmode=dirty  create files with a sync every ten, printing DIRTY n, until
 *                 QEMU is killed (leaves a journal to replay)
 *
 * Tree lines match ext4-durable-test's `tree` mode:
 *   d /path links=N
 *   f /path size=N links=N hash=FNV1A64(contents)
 *   l /path size=N links=N hash=FNV1A64(target)
 * then the guest powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <dirent.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>

static char cmdline_text[1024];

static void say(const char* format, ...)
{
    va_list list;
    va_start(list, format);
    vprintf(format, list);
    va_end(list);
    fflush(stdout);
}

static void halt_now(int code)
{
    say("OK_LINUX_EXIT code=%d\n", code);
    sync();
    /* Let the console's UART drain before power-off: a slow host otherwise
     * loses the last lines when QEMU exits (the trees with 255-byte names
     * are long, and a loaded host drains them slowly). */
    tcdrain(STDOUT_FILENO);
    struct timespec settle = {1, 0};
    nanosleep(&settle, NULL);
    reboot(RB_POWER_OFF);
    for (;;)
    {
        pause();
    }
}

static void must(int ok, const char* what)
{
    if (!ok)
    {
        say("OK_LINUX_FAIL %s: %s\n", what, strerror(errno));
        halt_now(1);
    }
}

static void load_modules(void)
{
    static const char* names[] = {
        "crc16",
        "crc32c_generic",
        "crc32c-intel",
        "libcrc32c",
        "mbcache",
        "jbd2",
        "ext4",
        "virtio",
        "virtio_ring",
        "virtio_pci_legacy_dev",
        "virtio_pci_modern_dev",
        "virtio_pci",
        "virtio_blk"
    };
    const size_t count = sizeof(names) / sizeof(names[0]);
    int loaded[sizeof(names) / sizeof(names[0])] = {0};
    for (int pass = 0; pass < 6; ++pass)
    {
        for (size_t i = 0; i < count; ++i)
        {
            if (loaded[i])
            {
                continue;
            }
            char path[128];
            snprintf(path, sizeof(path), "/modules/%s.ko", names[i]);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd < 0)
            {
                continue;
            }
            long result = syscall(SYS_finit_module, fd, "", 0);
            if (result == 0 || errno == EEXIST)
            {
                loaded[i] = 1;
            }
            close(fd);
        }
    }
    for (size_t i = 0; i < count; ++i)
    {
        if (!loaded[i] && strcmp(names[i], "crc32c-intel") != 0)
        {
            say("OK_LINUX_NOTE module %s not loaded\n", names[i]);
        }
    }
}

static uint64_t fnv(uint64_t hash, const unsigned char* data, size_t size)
{
    for (size_t i = 0; i < size; ++i)
    {
        hash = (hash ^ data[i]) * 1099511628211ull;
    }
    return hash;
}

#define MAX_LINES 8192
static char* lines[MAX_LINES];
static size_t line_count;

static void add_line(const char* text)
{
    if (line_count == MAX_LINES)
    {
        say("OK_LINUX_FAIL tree exceeds %d lines\n", MAX_LINES);
        halt_now(1);
    }
    lines[line_count++] = strdup(text);
}

static int by_name(const void* a, const void* b)
{
    return strcmp(*(char* const*)a, *(char* const*)b);
}

static void walk(const char* root, const char* relative)
{
    char path[2200];
    snprintf(path, sizeof(path), "%s%s", root, relative);
    DIR* directory = opendir(path);
    must(directory != NULL, "opendir");
    struct dirent* entry;
    while ((entry = readdir(directory)))
    {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
        {
            continue;
        }
        char child[2048], full[2200], line[2400];
        snprintf(child, sizeof(child), "%s/%s", relative, entry->d_name);
        snprintf(full, sizeof(full), "%s%s", root, child);
        struct stat status;
        must(lstat(full, &status) == 0, "lstat");
        if (S_ISDIR(status.st_mode))
        {
            snprintf(line, sizeof(line), "d %s links=%lu", child, (unsigned long)status.st_nlink);
            add_line(line);
            walk(root, child);
            continue;
        }
        uint64_t hash = 1469598103934665603ull;
        char kind = 'f';
        if (S_ISSOCK(status.st_mode))
        {
            kind = 's'; /* a socket inode: no contents to hash */
        }
        else if (S_ISLNK(status.st_mode))
        {
            char target[8192];
            ssize_t size = readlink(full, target, sizeof(target));
            must(size >= 0, "readlink");
            hash = fnv(hash, (const unsigned char*)target, (size_t)size);
            kind = 'l';
        }
        else
        {
            int fd = open(full, O_RDONLY | O_CLOEXEC);
            must(fd >= 0, "open for hash");
            unsigned char buffer[65536];
            ssize_t got;
            while ((got = read(fd, buffer, sizeof(buffer))) > 0)
            {
                hash = fnv(hash, buffer, (size_t)got);
            }
            must(got == 0, "read for hash");
            close(fd);
        }
        snprintf(
            line,
            sizeof(line),
            "%c %s size=%llu links=%lu hash=%016llx",
            kind,
            child,
            (unsigned long long)status.st_size,
            (unsigned long)status.st_nlink,
            (unsigned long long)hash
        );
        add_line(line);
    }
    closedir(directory);
}

static void print_tree(const char* label)
{
    line_count = 0;
    walk("/mnt", "");
    qsort(lines, line_count, sizeof(lines[0]), by_name);
    say("OK_TREE_BEGIN %s\n", label);
    for (size_t i = 0; i < line_count; ++i)
    {
        say("T %s\n", lines[i]);
        free(lines[i]);
    }
    say("OK_TREE_END %s lines=%zu\n", label, line_count);
}

static void pattern(unsigned char* out, size_t size, unsigned seed)
{
    for (size_t i = 0; i < size; ++i)
    {
        out[i] = (unsigned char)('a' + (i * 7 + seed * 13 + i / 97) % 26);
    }
}

static void write_file(const char* path, size_t size, unsigned seed)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    must(fd >= 0, path);
    unsigned char buffer[65536];
    for (size_t done = 0; done < size;)
    {
        size_t chunk = size - done < sizeof(buffer) ? size - done : sizeof(buffer);
        pattern(buffer, chunk, seed + (unsigned)(done / sizeof(buffer)));
        must(write(fd, buffer, chunk) == (ssize_t)chunk, "write");
        done += chunk;
    }
    must(close(fd) == 0, "close");
}

/* "<directory>long-<length>-" followed by letters, <length> bytes in all
 * after the directory (the durable writer's long_name() uses its own letters). */
static void long_name(char* out, const char* directory, int length, unsigned seed)
{
    int used = snprintf(out, 512, "%slong-%d-", directory, length);
    const int prefix = used - (int)strlen(directory);
    for (int i = prefix; i < length; ++i)
    {
        out[used++] = (char)('a' + (i * 5 + seed * 3) % 26);
    }
    out[used] = 0;
}

static int exists(const char* path)
{
    struct stat status;
    return lstat(path, &status) == 0;
}

/* Writes that cover what the durable writer must read back: new extents
 * (delayed allocation), a fragmented file, an indexed directory, fast and
 * block symlinks, hard links, renames across directories, unlinks and
 * truncation of files the durable writer created. */
static void linux_workload(void)
{
    must(mkdir("/mnt/linux", 0755) == 0, "mkdir /mnt/linux");
    write_file("/mnt/linux/small.txt", 23, 1);
    write_file("/mnt/linux/large.bin", 300 * 1024 + 17, 2);
    {
        int fd = open("/mnt/linux/large.bin", O_WRONLY | O_APPEND | O_CLOEXEC);
        must(fd >= 0 && write(fd, "linux-tail", 10) == 10 && close(fd) == 0, "append");
    }
    {
        int fd = open("/mnt/linux/fragmented.bin", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        must(fd >= 0, "fragmented");
        unsigned char buffer[37];
        for (int i = 0; i < 400; ++i)
        {
            pattern(buffer, sizeof(buffer), (unsigned)i);
            must(pwrite(fd, buffer, sizeof(buffer), (off_t)i * 8192) == (ssize_t)sizeof(buffer), "pwrite");
            if (i % 50 == 49)
            {
                must(fsync(fd) == 0, "fsync fragmented");
            }
        }
        must(close(fd) == 0, "close fragmented");
    }
    must(mkdir("/mnt/linux/many", 0755) == 0, "mkdir many");
    for (int i = 0; i < 600; ++i)
    {
        char path[128];
        snprintf(
            path,
            sizeof(path),
            "/mnt/linux/many/linux-entry-%04d-%c%c%c",
            i,
            'a' + i % 26,
            'a' + i / 26 % 26,
            'k' + i % 7
        );
        write_file(path, (size_t)(i % 5) * 300, (unsigned)i);
    }
    for (int i = 0; i < 600; i += 3)
    {
        char path[128];
        snprintf(
            path,
            sizeof(path),
            "/mnt/linux/many/linux-entry-%04d-%c%c%c",
            i,
            'a' + i % 26,
            'a' + i / 26 % 26,
            'k' + i % 7
        );
        must(unlink(path) == 0, "unlink many");
    }
    /* A small directory with small files: inline on inline_data volumes. */
    must(mkdir("/mnt/linux/tiny", 0755) == 0, "mkdir tiny");
    write_file("/mnt/linux/tiny/one", 12, 8);
    write_file("/mnt/linux/tiny/two", 40, 9);
    must(symlink("small.txt", "/mnt/linux/fast-link") == 0, "symlink fast");
    char target[300];
    memset(target, 'z', sizeof(target) - 1);
    target[sizeof(target) - 1] = 0;
    memcpy(target, "long/", 5);
    must(symlink(target, "/mnt/linux/block-link") == 0, "symlink block");
    must(link("/mnt/linux/small.txt", "/mnt/linux/small-hard") == 0, "link");
    /* Files of the durable writer's workload, when present. */
    if (exists("/mnt/small.txt"))
    {
        must(rename("/mnt/small.txt", "/mnt/linux/small-from-durable.txt") == 0, "rename durable small");
    }
    if (exists("/mnt/big.bin"))
    {
        must(truncate("/mnt/big.bin", 5000) == 0, "truncate down");
        must(truncate("/mnt/big.bin", 70000) == 0, "truncate up");
    }
    if (exists("/mnt/shrink.bin"))
    {
        must(unlink("/mnt/shrink.bin") == 0, "unlink durable shrink");
    }
    /* Long names up to 255 bytes and socket inodes (mknod S_IFSOCK), for the
     * durable writer to read back; Linux also renames and unlinks names the
     * durable writer made. */
    {
        char name[512], other[512];
        for (int length = 40; length <= 255; length += 43)
        {
            long_name(name, "/mnt/linux/", length, (unsigned)length);
            write_file(name, (size_t)length, (unsigned)length);
        }
        long_name(name, "/mnt/linux/", 255, 40);
        write_file(name, 255, 40);
        must(mknod("/mnt/linux/linux-sock", S_IFSOCK | 0644, 0) == 0, "mknod socket");
        long_name(name, "/mnt/linux/", 250, 42);
        must(mknod(name, S_IFSOCK | 0600, 0) == 0, "mknod long socket");
        long_name(name, "/mnt/linux/", 220, 43);
        must(mkdir(name, 0755) == 0, "mkdir long");
        long_name(other, "", 230, 44);
        char nested[1100];
        snprintf(nested, sizeof(nested), "%s/%s", name, other);
        write_file(nested, 99, 44);
        if (exists("/mnt/names/sock"))
        {
            must(unlink("/mnt/names/sock") == 0, "unlink durable socket");
        }
    }
    /* Two files with the same large attribute: ext4 shares one EA block
     * (h_refcount 2) between them. */
    unsigned char blob[1000];
    pattern(blob, sizeof(blob), 77);
    /* Only with the ext_attr feature (the gate asks for it per profile). */
    if (strstr(cmdline_text, "okxattr=1"))
    {
        write_file("/mnt/linux/xattr-a", 100, 5);
        write_file("/mnt/linux/xattr-b", 200, 6);
        must(setxattr("/mnt/linux/xattr-a", "user.blob", blob, sizeof(blob), 0) == 0, "setxattr a");
        must(setxattr("/mnt/linux/xattr-b", "user.blob", blob, sizeof(blob), 0) == 0, "setxattr b");
    }
    sync();
}

/* The shared attribute must still read back on whichever file remains. */
static void report_xattrs(void)
{
    static const char* paths[] = {"/mnt/linux/xattr-a", "/mnt/linux/xattr-b"};
    unsigned char blob[1000], got[1100];
    pattern(blob, sizeof(blob), 77);
    for (int i = 0; i < 2; ++i)
    {
        if (!exists(paths[i]))
        {
            continue;
        }
        ssize_t size = getxattr(paths[i], "user.blob", got, sizeof(got));
        say("OK_XATTR path=%s ok=%d\n",
            paths[i] + 4,
            size == (ssize_t)sizeof(blob) && !memcmp(got, blob, sizeof(blob)));
    }
}

static void dirty_workload(void)
{
    if (!exists("/mnt/dirty"))
    {
        must(mkdir("/mnt/dirty", 0755) == 0, "mkdir dirty");
    }
    /* An open, unlinked file at the kill: an orphan to reclaim (in the
     * orphan file when the feature is on, else on the classic list). */
    write_file("/mnt/dirty/held", 20000, 3);
    int held = open("/mnt/dirty/held", O_RDWR | O_CLOEXEC);
    must(held >= 0, "open held");
    must(unlink("/mnt/dirty/held") == 0, "unlink held");
    must(write(held, "still open", 10) == 10, "write held");
    sync();
    for (unsigned i = 0;; ++i)
    {
        char path[96];
        snprintf(path, sizeof(path), "/mnt/dirty/file-%06u", i);
        write_file(path, 100 + (i % 9) * 700, i);
        if (i % 10 == 9)
        {
            sync();
            say("DIRTY %u\n", i + 1);
        }
    }
}

int main(void)
{
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    int console = open("/dev/console", O_RDWR);
    if (console >= 0)
    {
        dup2(console, 0);
        dup2(console, 1);
        dup2(console, 2);
    }
    char* cmdline = cmdline_text;
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd >= 0)
    {
        ssize_t got = read(fd, cmdline, sizeof(cmdline_text) - 1);
        if (got > 0)
        {
            cmdline[got] = 0;
        }
        close(fd);
    }
    const char* mode = strstr(cmdline, "okmode=");
    char selected[16] = "tree";
    if (mode)
    {
        sscanf(mode + 7, "%15[a-z]", selected);
    }

    struct utsname_like
    {
        char text[256];
    } release = {{0}};

    fd = open("/proc/sys/kernel/osrelease", O_RDONLY);
    if (fd >= 0)
    {
        ssize_t got = read(fd, release.text, sizeof(release.text) - 1);
        if (got > 0)
        {
            release.text[got - 1] = 0;
        }
        close(fd);
    }
    say("OK_LINUX_BOOT release=%s mode=%s\n", release.text, selected);
    load_modules();
    for (int i = 0; i < 100 && !exists("/dev/vda"); ++i)
    {
        struct timespec pause_time = {0, 100 * 1000 * 1000};
        nanosleep(&pause_time, NULL);
    }
    must(exists("/dev/vda"), "no /dev/vda");
    must(mount("/dev/vda", "/mnt", "ext4", 0, NULL) == 0, "mount ext4");
    say("OK_LINUX_MOUNTED\n");
    if (!strcmp(selected, "dirty"))
    {
        dirty_workload();
    }
    print_tree("before");
    report_xattrs();
    if (!strcmp(selected, "write"))
    {
        linux_workload();
        print_tree("after");
    }
    must(umount("/mnt") == 0, "umount");
    say("OK_LINUX_UNMOUNTED\n");
    halt_now(0);
    return 0;
}
