// /proc/self/smaps after a few mappings of known use. Run it in a writable
// directory. Prints SMAPS_PASS.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum
{
    page = 4096
};

struct area
{
    unsigned long size, rss, pss, shared, own, anonymous;
    char mode[5];
    int found;
};

static int bad;

static struct area look(const void* address)
{
    struct area out = {0};
    char line[512], key[64];
    unsigned long first, last, value;
    FILE* file = fopen("/proc/self/smaps", "r");
    int here = 0;
    while (file && fgets(line, sizeof line, file))
    {
        char mode[5];
        if (sscanf(line, "%lx-%lx %4s", &first, &last, mode) == 3)
        {
            // The name starts after the fifth space, also when there is none.
            const char* name = line;
            for (int i = 0; name && i < 5; ++i)
            {
                name = strchr(name + 1, ' ');
            }
            if (!name)
            {
                bad = 1;
                printf("SMAPS_FAIL short line: %s", line);
            }
            here = first <= (unsigned long)address && (unsigned long)address < last;
            if (here)
            {
                out.found = 1;
                memcpy(out.mode, mode, sizeof mode);
            }
        }
        else if (here && sscanf(line, "%63[^:]: %lu kB", key, &value) == 2)
        {
            out.size += strcmp(key, "Size") ? 0 : value;
            out.rss += strcmp(key, "Rss") ? 0 : value;
            out.pss += strcmp(key, "Pss") ? 0 : value;
            out.shared += strncmp(key, "Shared_", 7) || strstr(key, "Hugetlb") ? 0 : value;
            out.own += strncmp(key, "Private_", 8) || strstr(key, "Hugetlb") ? 0 : value;
            out.anonymous += strcmp(key, "Anonymous") ? 0 : value;
        }
    }
    if (file)
    {
        fclose(file);
    }
    return out;
}

static void expect(const char* what, const void* address, struct area want)
{
    const struct area got = look(address);
    if (!got.found || strcmp(got.mode, want.mode) || got.size != want.size || got.rss != want.rss || got.pss != want.pss
        || got.shared != want.shared || got.own != want.own || got.anonymous != want.anonymous)
    {
        bad = 1;
        printf(
            "SMAPS_FAIL %s: found=%d %s size=%lu rss=%lu pss=%lu shared=%lu private=%lu anonymous=%lu\n",
            what,
            got.found,
            got.mode,
            got.size,
            got.rss,
            got.pss,
            got.shared,
            got.own,
            got.anonymous
        );
    }
}

int main(void)
{
    // Guard pages keep the areas apart.
    char* base = mmap(0, 40 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *heap = base + page, *copy = base + 12 * page, *file = base + 24 * page;
    const int fd = open("smaps.data", O_RDWR | O_CREAT | O_TRUNC, 0600);
    unlink("smaps.data");
    if (base == MAP_FAILED || fd < 0 || ftruncate(fd, 8 * page) || mprotect(heap, 8 * page, PROT_READ | PROT_WRITE)
        || mprotect(copy, 8 * page, PROT_READ | PROT_WRITE)
        || mmap(file, 8 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != file)
    {
        perror("SMAPS_FAIL setup");
        return 1;
    }
    // Every page: a fault may bring in more than the one it needs.
    memset(heap, 1, 8 * page);
    memset(copy, 1, 8 * page);
    memset(file, 1, 8 * page);
    expect("private", heap, (struct area){32, 32, 32, 0, 32, 32, "rw-p", 1});
    expect("file", file, (struct area){32, 32, 32, 0, 32, 0, "rw-s", 1});
    int ready[2], leave[2];
    char byte = 0;
    if (pipe(ready) || pipe(leave))
    {
        return 1;
    }
    const pid_t child = fork();
    if (!child)
    {
        copy[0] = 2;
        file[0] = 2;
        write(ready[1], &byte, 1);
        read(leave[0], &byte, 1);
        _exit(0);
    }
    read(ready[0], &byte, 1);
    // One of the eight pages was copied; seven have two users.
    expect("copy on write", copy, (struct area){32, 32, 18, 28, 4, 32, "rw-p", 1});
    write(leave[1], &byte, 1);
    waitpid(child, 0, 0);
    expect("alone again", copy, (struct area){32, 32, 32, 0, 32, 32, "rw-p", 1});
    puts(bad ? "SMAPS_FAIL" : "SMAPS_PASS");
    return bad;
}
