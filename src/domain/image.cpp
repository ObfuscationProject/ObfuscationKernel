#include "image.hpp"

#include <bit>

namespace ok::domain
{
namespace
{
// FIPS 180-4, SHA-256. Admission inputs are bounded before hashing.
constexpr u32 constants[] = {0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
                             0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
                             0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
                             0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
                             0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
                             0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
                             0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
                             0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
                             0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
                             0xc67178f2};

void compress(u32 (&state)[8], const u8* block)
{
    using std::rotr;
    u32 w[64];
    for (usize i = 0; i < 16; ++i)
    {
        w[i] = u32{block[i * 4]} << 24 | u32{block[i * 4 + 1]} << 16 | u32{block[i * 4 + 2]} << 8 | block[i * 4 + 3];
    }
    for (usize i = 16; i < 64; ++i)
    {
        const auto x = w[i - 15], y = w[i - 2];
        w[i] = w[i - 16] + (rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3)) + w[i - 7] + (rotr(y, 17) ^ rotr(y, 19) ^ (y >> 10));
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (usize i = 0; i < 64; ++i)
    {
        const auto t = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + constants[i] + w[i];
        const auto s = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t;
        d = c;
        c = b;
        b = a;
        a = t + s;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

u64 little(Bytes bytes, usize offset, usize width = 8)
{
    u64 n = 0;
    for (usize i = 0; i < width; ++i)
    {
        n |= u64{bytes[offset + i]} << (8 * i);
    }
    return n;
}

// The manifest is captured, compared with its digest and then read, in this order.
Status describe(Bytes manifest, const Policy& policy, const std::array<u32, 16>& expected)
{
    u8 copy[64];
    if (manifest.size() != sizeof(copy))
    {
        return Status::denied("domain manifest size");
    }
    __builtin_memcpy(copy, manifest.data(), sizeof(copy));
    if (sha256(copy) != policy.manifest)
    {
        return Status::denied("domain digest");
    }
    for (usize i = 0; i < expected.size(); ++i)
    {
        if (little(copy, 4 * i, 4) != expected[i])
        {
            return Status::unsupported("domain manifest");
        }
    }
    return Status::success();
}

constexpr usize whole_pages(usize bytes)
{
    return (bytes + LL_PAGE - 1) & ~usize{LL_PAGE - 1};
}
} // namespace

Digest sha256(Bytes bytes)
{
    u32 state[] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const u64 bits = static_cast<u64>(bytes.size()) * 8;
    while (bytes.size() >= 64)
    {
        compress(state, bytes.data());
        bytes = bytes.subspan(64);
    }
    u8 tail[128]{};
    for (usize i = 0; i < bytes.size(); ++i)
    {
        tail[i] = bytes[i];
    }
    tail[bytes.size()] = 0x80;
    const usize end = bytes.size() < 56 ? 64 : 128;
    for (usize i = 0; i < 8; ++i)
    {
        tail[end - 1 - i] = static_cast<u8>(bits >> (8 * i));
    }
    compress(state, tail);
    if (end == 128)
    {
        compress(state, tail + 64);
    }
    Digest out{};
    for (usize i = 0; i < out.size(); ++i)
    {
        out[i] = static_cast<u8>(state[i / 4] >> (24 - (i % 4) * 8));
    }
    return out;
}

Status admit(Image& image, Bytes file, Bytes manifest, const Policy& policy)
{
    image.size = 0;
    image.entry = 0;
    if (policy.authority != Authority::exact || file.size() <= LL_PAGE || file.size() > 4 * LL_PAGE)
    {
        return Status::denied("domain policy or input size");
    }
    // Parse and publish only from this capture, even for a restart.
    u8 copy[4 * LL_PAGE];
    __builtin_memcpy(copy, file.data(), file.size());
    const Bytes elf{copy, file.size()};
    if (sha256(elf) != policy.image)
    {
        return Status::denied("domain digest");
    }
    if (auto status = describe(
            manifest,
            policy,
            {LL_MAGIC,
             LL_MAJOR,
             LL_MINOR,
             LL_X86_64,
             LL_PAGE,
             LL_SPLIT_BLOCK,
             LL_SLOT,
             LL_PCI_ID,
             LL_ARENA_PAGES,
             LL_QUEUE_SIZE,
             LL_TICK_NS,
             LL_SLOTS,
             2,
             1,
             0,
             0}
        );
        !status)
    {
        return status;
    }
    // Exactly one RX PT_LOAD and only null, text and section-name sections.
    const auto pc = little(elf, 24), sections = little(elf, 40), size = little(elf, 96);
    if (little(elf, 0) != 0x00010102464c457full || little(elf, 8) != 0 || little(elf, 16, 2) != 3
        || little(elf, 18, 2) != LL_X86_64 || little(elf, 20, 4) != 1 || little(elf, 32) != 64
        || little(elf, 48, 4) != 0 || little(elf, 52, 2) != 64 || little(elf, 54, 2) != 56 || little(elf, 56, 2) != 1
        || little(elf, 58, 2) != 64 || little(elf, 60, 2) != 3 || little(elf, 62, 2) != 2 || little(elf, 64, 4) != 1
        || little(elf, 68, 4) != 5 || little(elf, 72) != LL_PAGE || little(elf, 80) != LL_PAGE
        || little(elf, 88) != LL_PAGE || !size || size > sizeof(image.text) || size > elf.size() - LL_PAGE
        || little(elf, 104) != size || little(elf, 112) != LL_PAGE || pc < LL_PAGE || pc - LL_PAGE >= size
        || sections < LL_PAGE + size || sections != elf.size() - 192 || (sections & 7))
    {
        return Status::exec_format("domain load segment");
    }
    const auto sh = static_cast<usize>(sections);
    for (usize i = 0; i < 64; ++i)
    {
        if (elf[sh + i])
        {
            return Status::exec_format("domain null section");
        }
    }
    if (little(elf, sh + 68, 4) != 1 || little(elf, sh + 72) != 6 || little(elf, sh + 80) != LL_PAGE
        || little(elf, sh + 88) != LL_PAGE || little(elf, sh + 96) != size || little(elf, sh + 132, 4) != 3
        || little(elf, sh + 136) != 0 || little(elf, sh + 152) != LL_PAGE + size
        || little(elf, sh + 160) > sections - LL_PAGE - size)
    {
        return Status::exec_format("domain sections or imports");
    }
    __builtin_memset(image.text, 0, sizeof(image.text));
    __builtin_memcpy(image.text, copy + LL_PAGE, size);
    image.size = static_cast<usize>(size);
    image.entry = static_cast<usize>(pc - LL_PAGE);
    return Status::success();
}

Status load(Program& program, Bytes file, const Policy& policy, u32 target)
{
    program.code = program.text = program.rodata = program.data = program.entry = 0;
    if (policy.authority != Authority::exact || !program.file || file.size() <= LL_PAGE
        || file.size() > program.capacity)
    {
        return Status::denied("domain policy or input size");
    }
    if (target != LL_X86_64 && target != LL_AARCH64)
    {
        return Status::unsupported("domain profile");
    }
    const usize limit = program.capacity - LL_PAGE;
    __builtin_memcpy(program.file, file.data(), file.size());
    const Bytes elf{program.file, file.size()};
    if (sha256(elf) != policy.image)
    {
        return Status::denied("domain digest");
    }
    // A fixed ELF64 program. Section headers describe nothing the loader uses.
    if (little(elf, 0) != 0x00010102464c457full || little(elf, 8) != 0 || little(elf, 16, 2) != 2
        || little(elf, 18, 2) != target || little(elf, 20, 4) != 1 || little(elf, 32) != 64 || little(elf, 48, 4) != 0
        || little(elf, 52, 2) != 64 || little(elf, 54, 2) != 56 || little(elf, 56, 2) != 3)
    {
        return Status::exec_format("domain program header");
    }
    // Each load begins at the first free page, and the file mirrors the memory one page later.
    constexpr u32 flags[] = {5, 4, 6};
    usize ends[3], at = 0, filled = 0;
    for (usize i = 0; i < 3; ++i)
    {
        const usize ph = 64 + 56 * i;
        const u64 stored = little(elf, ph + 32), size = little(elf, ph + 40);
        if (little(elf, ph, 4) != 1 || little(elf, ph + 4, 4) != flags[i] || little(elf, ph + 8) != LL_PAGE + at
            || little(elf, ph + 16) != LL_IMAGE_BASE + at || little(elf, ph + 24) != LL_IMAGE_BASE + at
            || little(elf, ph + 48) != LL_PAGE || !stored || stored > size || (i < 2 && stored != size)
            || size > limit - at || LL_PAGE + at + stored > elf.size())
        {
            return Status::exec_format("domain load segment");
        }
        filled = at + static_cast<usize>(stored);
        if (i == 0)
        {
            program.code = filled;
        }
        ends[i] = at = whole_pages(at + static_cast<usize>(size));
    }
    const u64 entry = little(elf, 24);
    if (entry < LL_IMAGE_BASE || entry - LL_IMAGE_BASE >= program.code)
    {
        return Status::exec_format("domain entry");
    }
    // The rest of the capture is the driver's zeroed memory, not what followed it in the file.
    __builtin_memset(program.file + LL_PAGE + filled, 0, program.capacity - LL_PAGE - filled);
    program.entry = static_cast<usize>(entry - LL_IMAGE_BASE);
    program.text = ends[0];
    program.rodata = ends[1];
    program.data = ends[2];
    return Status::success();
}

Status admit(Program& program, Bytes file, Bytes manifest, const Policy& policy, u32 target)
{
    program.code = 0;
    const bool pc = target == LL_X86_64;
    if (auto status = describe(
            manifest,
            policy,
            {LL_MAGIC,
             LL_MAJOR,
             LL_NET_MINOR,
             target,
             LL_PAGE,
             LL_SPLIT_NET,
             pc ? LL_NET_SLOT : 0u,
             pc ? LL_NET_PCI_ID : 1u,
             LL_HEAP_PAGES,
             LL_QUEUE_SIZE,
             LL_TICK_NS,
             LL_SLOTS,
             LL_IMAGE_PAGES,
             1,
             0,
             0}
        );
        !status)
    {
        return status;
    }
    return load(program, file, policy, target);
}

Result<PciPackage> describe_pci(Bytes manifest, const Policy& policy, u32 target)
{
    if (manifest.size() < 64 + sizeof(ll_pci_match) || manifest.size() > 64 + LL_PCI_MATCHES * sizeof(ll_pci_match))
    {
        return Status::denied("domain manifest size");
    }
    // The caller keeps the manifest in kernel memory for the whole life of the domain.
    if (policy.authority != Authority::exact || sha256(manifest) != policy.manifest)
    {
        return Status::denied("domain digest");
    }
    const PciPackage package{
        .profile = static_cast<u32>(little(manifest, 20, 4)),
        .heap_pages = static_cast<u32>(little(manifest, 32, 4)),
        .matches = static_cast<u32>(little(manifest, 24, 4)),
    };
    const bool graphics = package.profile == (LL_PCI | LL_GRAPHICS);
    const u32 expected[] = {
        LL_MAGIC,
        LL_MAJOR,
        graphics ? LL_GRAPHICS_MINOR : LL_PCI_MINOR,
        target,
        LL_PAGE,
        package.profile,
        package.matches,
        LL_PCI_RUN,
        package.heap_pages,
        0,
        LL_TICK_NS,
        LL_SLOTS,
        LL_PCI_IMAGE_PAGES,
        1,
        0,
        0
    };
    for (usize i = 0; i < 16; ++i)
    {
        if (little(manifest, 4 * i, 4) != expected[i])
        {
            return Status::unsupported("domain manifest");
        }
    }
    if (!(package.profile & LL_PCI) || (!graphics && (package.profile & ~(LL_PCI | LL_ETHERNET))) || !package.heap_pages
        || package.heap_pages > LL_PCI_HEAP_PAGES || package.heap_pages % (LL_PCI_RUN / LL_PAGE) || !package.matches
        || manifest.size() != 64 + package.matches * sizeof(ll_pci_match))
    {
        return Status::unsupported("domain manifest");
    }
    return package;
}

ll_pci_match pci_match(Bytes manifest, usize index)
{
    const usize at = 64 + index * sizeof(ll_pci_match);
    const auto word = [&](usize i) { return static_cast<u32>(little(manifest, at + 4 * i, 4)); };
    return {word(0), word(1), word(2), word(3)};
}
} // namespace ok::domain
