// Randomized model of names on an ext4 volume. The driver runs below the VFS
// over a memory disk and is compared after every call with a flat reference
// model: node and page eviction, exhausted memory, a full disk, exhausted
// inodes, I/O errors with recovery, and several hosted CPUs on one mount.
// A name that exists is never reported missing, whatever fails below it.
// Host threads stand in for CPUs. No transport or guest executes.
#include "../../src/fs/split_sync.hpp"
#include "ext4_realtime_model.hpp"
#include "ok/block/submission.hpp"
#include "ok/memory/physical_map.hpp"
#include "ok/smp/lock.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

// The damage cases need the place of an inode and of a directory block.
#define private public
#include "ok/fs/ext4/layout.hpp"
#undef private

using namespace ok;
using namespace ok::fs;
using Image = std::vector<std::byte>;
using Code = StatusCode;

namespace
{
thread_local std::string context;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "ext4 reliability:%d: %s [%s]\n", __LINE__, #__VA_ARGS__, context.c_str());           \
            std::_Exit(1);                                                                                             \
        }                                                                                                              \
    } while (false)

std::string work_directory;
unsigned seed_base{1};

Image load(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(file), {}};
    CHECK(!bytes.empty() && bytes.size() % 512 == 0);
    Image image(bytes.size());
    std::memcpy(image.data(), bytes.data(), bytes.size());
    return image;
}

// The checked copy stays in memory: hundreds of them would wait for the disk.
void fsck(const Image& image)
{
    static const int file = memfd_create("ext4-reliability", 0);
    CHECK(file >= 0 && !ftruncate(file, static_cast<off_t>(image.size())));
    for (usize done = 0; done < image.size();)
    {
        const auto count = pwrite(file, image.data() + done, image.size() - done, static_cast<off_t>(done));
        CHECK(count > 0);
        done += static_cast<usize>(count);
    }
    const auto command = "e2fsck -fn /proc/" + std::to_string(getpid()) + "/fd/" + std::to_string(file) + " 2>&1";
    auto* const output = popen(command.c_str(), "r");
    CHECK(output);
    std::string text;
    for (std::array<char, 4096> part; const auto count = std::fread(part.data(), 1, part.size(), output);)
    {
        text.append(part.data(), count);
    }
    if (pclose(output))
    {
        std::fputs(text.c_str(), stderr);
        CHECK(!"e2fsck reports damage");
    }
}

// The provider gate serializes every call, except the polls of a tag.
class Disk final
    : public driver::BlockDevice
    , public driver::BlockQueue
{
public:
    explicit Disk(Image image, usize queue_depth = 0)
        : bytes(std::move(image))
        , depth(queue_depth)
    {
    }

    Image bytes;
    const usize depth;
    std::atomic<bool> broken{};     // An injected error was returned.
    std::atomic<i64> countdown{-1}; // Transfers until the injected error.
    std::atomic<bool> writes_only{};
    std::atomic<usize> transfers{};

    driver::BlockGeometry geometry() const override
    {
        return {bytes.size() / 512, 512, true};
    }

    driver::BlockQueue* block_queue() override
    {
        return depth ? this : nullptr;
    }

    driver::BlockLimits limits() const override
    {
        return {depth, 8192, true};
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        CHECK(first * 512 + out.size() <= bytes.size());
        if (fails(false))
        {
            return Status::io_error("injected read error");
        }
        std::memcpy(out.data(), bytes.data() + first * 512, out.size());
        return {};
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        CHECK(first * 512 + in.size() <= bytes.size());
        if (fails(true))
        {
            // Some of the sectors arrived.
            std::memcpy(bytes.data() + first * 512, in.data(), transfers % (in.size() / 512) * 512);
            return Status::io_error("injected write error");
        }
        std::memcpy(bytes.data() + first * 512, in.data(), in.size());
        return {};
    }

    Status flush() override
    {
        return fails(true) ? Status::io_error("injected flush error") : Status{};
    }

    Result<u64> submit(driver::BlockTransfer transfer) override
    {
        const std::lock_guard hold(gate_);
        if (pending_.size() == depth
            || (!pending_.empty() && (transfer.barrier() || pending_.front().transfer.barrier())))
        {
            return Status::busy("queue is full");
        }
        pending_.push_back({++tags_, transfer, 1});
        return tags_;
    }

    Result<bool> poll_tag(u64 tag) override
    {
        const std::lock_guard hold(gate_);
        const auto item = std::ranges::find(pending_, tag, &Pending::tag);
        CHECK(item != pending_.end());
        if (item->delay--)
        {
            return false;
        }
        const auto transfer = item->transfer;
        pending_.erase(item);
        using Kind = driver::BlockTransfer::Kind;
        const auto status = transfer.kind == Kind::read    ? read_blocks(transfer.first_block, transfer.out)
                            : transfer.kind == Kind::write ? write_blocks(transfer.first_block, transfer.in)
                                                           : flush();
        return status ? Result<bool>{true} : Result<bool>{status};
    }

private:
    struct Pending
    {
        u64 tag;
        driver::BlockTransfer transfer;
        unsigned delay;
    };

    bool fails(bool write)
    {
        ++transfers;
        if (countdown < 0 || (writes_only && !write) || countdown--)
        {
            return false;
        }
        broken = true;
        return true;
    }

    std::mutex gate_;
    std::vector<Pending> pending_;
    u64 tags_{};
};

// Few frames: the node table, the file pages and the metadata cache compete.
memory::MemoryManager& pages()
{
    using namespace memory;
    alignas(4096) static std::array<std::byte, 640 * 4096> ram{};
    static MemoryManager manager;
    static const bool ready = []
    {
        PhysicalMemoryMap map;
        return map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), RegionType::usable}, MapSource::fdt)
               && map.normalize(4096) && manager.initialize(map, 4096) && manager.initialize_objects();
    }();
    CHECK(ready);
    return manager;
}

// Takes every free frame but a few.
class Hog final
{
public:
    explicit Hog(usize keep)
    {
        while (pages().frames().free_frames() > keep)
        {
            auto frame = pages().frames().allocate();
            if (!frame)
            {
                break;
            }
            frames_.push_back(frame.value());
        }
    }

    ~Hog()
    {
        for (auto frame : frames_)
        {
            CHECK(pages().frames().release(frame));
        }
    }

private:
    std::vector<memory::PhysicalFrame> frames_;
};

Ext4TimestampPolicy timestamps{Ext4TimestampPolicy::unqualified};

struct Mount
{
    explicit Mount(Disk& device, bool writable = true)
        : disk(device)
        , filesystem(std::make_unique<Ext4FileSystem>())
        , vfs(std::make_unique<VirtualFileSystem>())
    {
        Ext4MountOptions options{writable, timestamps};
        options.batch_operations = 16;
        options.page_memory = &pages();
        options.cache_pages = 24;
        const auto status = filesystem->mount(disk, options);
        if (!status)
        {
            context += " mount: " + std::string(status.message());
        }
        CHECK(status);
        CHECK(vfs->create("/mnt", NodeType::directory) && vfs->mount("/mnt", *filesystem->root()));
    }

    ~Mount()
    {
        vfs.reset();
        filesystem.reset();
    }

    Disk& disk;
    std::unique_ptr<Ext4FileSystem> filesystem;
    std::unique_ptr<VirtualFileSystem> vfs;
};

struct Entry
{
    NodeType type{};
    u32 links{};
    std::string data; // The contents, or the target of a symbolic link.
};

struct Model
{
    std::map<std::string, u32> names; // Path below the worker's root to inode.
    std::map<u32, Entry> inodes;
    u32 last{};

    const Entry* find(const std::string& path) const
    {
        const auto at = names.find(path);
        return at == names.end() ? nullptr : &inodes.at(at->second);
    }

    std::vector<std::string> children(const std::string& directory) const
    {
        std::vector<std::string> out;
        const auto prefix = directory.empty() ? "" : directory + "/";
        for (auto at = names.lower_bound(prefix); at != names.end() && at->first.starts_with(prefix); ++at)
        {
            if (at->first.find('/', prefix.size()) == std::string::npos)
            {
                out.push_back(at->first.substr(prefix.size()));
            }
        }
        return out;
    }

    void drop(const std::string& path)
    {
        const auto number = names.at(path);
        names.erase(path);
        if (!--inodes.at(number).links)
        {
            inodes.erase(number);
        }
    }

    // Names, types, links and targets. A crash may leave any file size.
    std::vector<std::string> shape() const
    {
        std::vector<std::string> out;
        for (const auto& [path, number] : names)
        {
            const auto& entry = inodes.at(number);
            out.push_back(
                path + '|' + std::to_string(int(entry.type)) + '|'
                + (entry.type == NodeType::symlink ? entry.data : std::to_string(entry.links))
            );
        }
        return out;
    }
};

std::span<const std::byte> as_bytes(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

struct Counts
{
    std::map<std::string, usize> calls, refused;
};

class Worker final
{
public:
    Worker(Mount& mount, std::string root, unsigned seed)
        : random_(seed)
        , root_("/mnt" + root)
        , mount_(&mount)
    {
    }

    Model model;
    Counts counts;
    std::set<u32> touched; // Files written since the last sync, also in vain.
    std::vector<Model> doubts;
    bool legacy{}, scarce{}; // Whether memory may run out.
    unsigned name_count{24};

    void rebind(Mount& mount)
    {
        CHECK(handles_.empty());
        mount_ = &mount;
    }

    u32 pick(u32 bound)
    {
        return static_cast<u32>(random_() % bound);
    }

    // True when the call took effect. A refusal must say why, and an error
    // below must not look like a missing name.
    bool took(const char* name, const std::string& path, const Status& status, Code wanted)
    {
        context = std::string(name) + ' ' + path + ": " + std::string(status.message());
        ++counts.calls[name];
        const auto code = status.code();
        if (code == wanted)
        {
            return code == Code::ok;
        }
        const bool space = code == Code::no_space || (legacy && code == Code::overflow);
        if (space && wanted == Code::ok)
        {
            ++counts.refused[name];
            return false;
        }
        if (code == Code::no_memory && scarce)
        {
            return false;
        }
        CHECK(mount_->disk.broken && (code == Code::io_error || (legacy && doubted(path, code))));
        return false;
    }

    // A failed change that touched nothing half way leaves the mount readable.
    // It may have taken effect or not, but only its own names are in doubt.
    bool doubted(const std::string& path, Code code) const
    {
        return std::ranges::any_of(
            doubts,
            [&](const Model& state) { return code != Code::not_found || !state.find(path); }
        );
    }

    // The change of a namespace call. After an error below, the journal may
    // still hold it: the next mount shows either outcome.
    void change(
        const char* name,
        const std::string& path,
        const Status& status,
        Code wanted,
        const std::function<void(Model&)>& apply
    )
    {
        if (took(name, path, status, wanted))
        {
            apply(model);
        }
        else if (wanted == Code::ok && status.code() == Code::io_error)
        {
            doubts.push_back(model);
            apply(doubts.back());
        }
    }

    std::string full(const std::string& path) const
    {
        return path.empty() ? root_ : root_ + '/' + path;
    }

    std::string directory()
    {
        std::vector<std::string> all{""};
        for (const auto& [path, number] : model.names)
        {
            if (model.inodes.at(number).type == NodeType::directory && std::ranges::count(path, '/') < 3)
            {
                all.push_back(path);
            }
        }
        return all[pick(static_cast<u32>(all.size()))];
    }

    // Every second name is long, so that directories grow and split soon.
    std::string leaf()
    {
        const auto number = pick(name_count);
        auto name = "n" + std::to_string(number);
        return number % 2 ? name + std::string(120 + number * 5 % 110, char('a' + number % 26)) : name;
    }

    std::string candidate()
    {
        const auto parent = directory();
        return parent.empty() ? leaf() : parent + '/' + leaf();
    }

    std::string existing(std::optional<NodeType> type = {})
    {
        std::vector<const std::string*> all;
        for (const auto& [path, number] : model.names)
        {
            if (!type || model.inodes.at(number).type == *type)
            {
                all.push_back(&path);
            }
        }
        return all.empty() ? std::string{} : *all[pick(static_cast<u32>(all.size()))];
    }

    std::string text(usize size)
    {
        std::string out(size, '\0');
        const auto first = pick(251);
        for (usize i = 0; i < size; ++i)
        {
            out[i] = static_cast<char>('!' + (first + i * 7 + i / 512) % 90);
        }
        return out;
    }

    void make(NodeType type)
    {
        const auto path = candidate();
        const auto wanted = model.find(path) ? Code::already_exists : Code::ok;
        std::string target;
        const char* name = type == NodeType::directory ? "mkdir" : "create";
        Status status;
        if (type == NodeType::symlink)
        {
            name = "symlink";
            target = text(pick(2) ? 20 : 100);
            std::ranges::replace(target, '/', '_');
            status = mount_->vfs->create({}, full(path), type, 0777, 0, 0, target);
        }
        else
        {
            status = mount_->vfs->create(full(path), type);
        }
        change(
            name,
            path,
            status,
            wanted,
            [&](Model& next)
            {
                next.names[path] = ++next.last;
                next.inodes[next.last] = {type, 1, target};
            }
        );
    }

    void link()
    {
        const auto source = existing(NodeType::regular), path = candidate();
        if (source.empty())
        {
            return;
        }
        const auto wanted = model.find(path) ? Code::already_exists : Code::ok;
        change(
            "link",
            path,
            mount_->vfs->link(full(source), full(path)),
            wanted,
            [&](Model& next)
            {
                const auto number = next.names.at(source);
                next.names[path] = number;
                ++next.inodes.at(number).links;
            }
        );
    }

    void remove()
    {
        const auto path = pick(4) ? existing() : candidate();
        if (path.empty())
        {
            return;
        }
        const auto* entry = model.find(path);
        const bool directory = entry && entry->type == NodeType::directory;
        const auto wanted = !entry                                       ? Code::not_found
                            : directory && !model.children(path).empty() ? Code::not_empty
                                                                         : Code::ok;
        const auto status = directory ? mount_->vfs->rmdir(full(path)) : mount_->vfs->unlink(full(path));
        change(directory ? "rmdir" : "unlink", path, status, wanted, [&](Model& next) { next.drop(path); });
    }

    void rename()
    {
        const auto from = pick(8) ? existing() : candidate();
        const auto to = pick(3) ? candidate() : existing();
        if (from.empty() || to.empty())
        {
            return;
        }
        const auto* source = model.find(from);
        const auto* target = model.find(to);
        auto wanted = Code::ok;
        if (!source)
        {
            wanted = Code::not_found;
        }
        else if (from != to && to.starts_with(from + '/'))
        {
            if (target)
            {
                return; // Two refusals apply.
            }
            wanted = Code::invalid_argument;
        }
        else if (target && source != target)
        {
            const bool directory = target->type == NodeType::directory;
            wanted = source->type != NodeType::directory && directory    ? Code::is_directory
                     : source->type == NodeType::directory && !directory ? Code::not_directory
                     : directory && !model.children(to).empty()          ? Code::not_empty
                                                                         : Code::ok;
        }
        const bool same = source == target, replaces = target != nullptr;
        change(
            "rename",
            from + " -> " + to,
            mount_->vfs->rename(full(from), full(to)),
            wanted,
            [&](Model& next)
            {
                if (same)
                {
                    return;
                }
                const auto number = next.names.at(from);
                if (replaces)
                {
                    next.drop(to);
                }
                next.names.erase(from);
                std::map<std::string, u32> moved;
                for (auto at = next.names.lower_bound(from + '/');
                     at != next.names.end() && at->first.starts_with(from + '/');)
                {
                    moved[to + at->first.substr(from.size())] = at->second;
                    at = next.names.erase(at);
                }
                next.names.merge(moved);
                next.names[to] = number;
            }
        );
    }

    std::optional<PathReference> open(const std::string& path)
    {
        auto found = mount_->vfs->resolve({}, full(path), FinalComponent::no_follow);
        const auto wanted = path.empty() || model.find(path) ? Code::ok : Code::not_found;
        if (!took("open", path, found.status(), wanted))
        {
            return {};
        }
        return std::move(found).value();
    }

    void stat()
    {
        const auto path = pick(3) ? existing() : candidate();
        if (path.empty())
        {
            return;
        }
        const auto* entry = model.find(path);
        const auto found = mount_->vfs->stat_at({}, full(path), FinalComponent::no_follow);
        if (took("stat", path, found.status(), entry ? Code::ok : Code::not_found))
        {
            const auto& metadata = found.value();
            CHECK(metadata.type == entry->type || !doubts.empty());
            if (mount_->disk.broken)
            {
                return;
            }
            CHECK(entry->type == NodeType::directory ? metadata.link_count >= 2 : metadata.link_count == entry->links);
            CHECK(entry->type != NodeType::regular || metadata.size == entry->data.size());
        }
    }

    // As the native runtime calls it: a parked checkpoint is polled between turns.
    Result<usize> captured(Node& node, const std::function<Result<usize>()>& call)
    {
        for (;;)
        {
            SyncTicket ticket;
            auto result = [&]
            {
                const SyncScope scope(&node, ticket);
                return call();
            }();
            if (!ticket.mount)
            {
                return result;
            }
            Status status{};
            while (ticket.mount)
            {
                std::this_thread::yield();
                status = ticket.poll();
            }
            if (!status)
            {
                return status;
            }
            if (!ticket.retry)
            {
                return ticket.mutation ? ticket.accepted : usize{};
            }
        }
    }

    void write_to(Node& node, const std::string& path, std::string& data)
    {
        const bool append = pick(3);
        usize offset = append ? data.size() : pick(static_cast<u32>(data.size() + 1));
        const auto input = text(1 + pick(pick(4) ? 700 : 9000));
        if (data.size() + input.size() > 48 * 1024)
        {
            return;
        }
        const auto written = captured(node, [&] { return node.write_some(offset, as_bytes(input), append); });
        if (took("write", path, written.status(), Code::ok))
        {
            const auto accepted = written.value();
            CHECK(accepted && accepted <= input.size() && (!append || offset == data.size()));
            counts.refused["write"] += accepted < input.size();
            data.resize(std::max(data.size(), offset + accepted));
            data.replace(offset, accepted, input, 0, accepted);
        }
    }

    void read_from(Node& node, const std::string& path, const std::string& data)
    {
        std::array<std::byte, 4096> buffer;
        for (usize at = 0; at <= data.size(); at += buffer.size())
        {
            const auto count = node.read_chunk(at, buffer);
            if (!took("read", path, count.status(), Code::ok))
            {
                return;
            }
            if (mount_->disk.broken)
            {
                continue; // A failed write may have changed any part.
            }
            CHECK(count.value() == std::min(buffer.size(), data.size() - at));
            CHECK(!std::memcmp(buffer.data(), data.data() + at, count.value()));
        }
    }

    void file_call(unsigned action)
    {
        const auto path = existing(NodeType::regular);
        if (path.empty())
        {
            return;
        }
        auto held = open(path);
        if (!held)
        {
            return;
        }
        auto& node = *held->node();
        const auto number = model.names.at(path);
        auto& data = model.inodes.at(number).data;
        if (action < 2)
        {
            touched.insert(number);
        }
        if (action == 0)
        {
            write_to(node, path, data);
        }
        else if (action == 1)
        {
            const usize size = pick(3) ? pick(static_cast<u32>(data.size() + 1)) : pick(20000);
            if (took("truncate", path, node.truncate(size), Code::ok))
            {
                data.resize(size);
            }
        }
        else if (action == 2)
        {
            read_from(node, path, data);
        }
        else
        {
            const auto status = captured(
                node,
                [&]() -> Result<usize>
                {
                    const auto synced = node.sync();
                    return synced ? Result<usize>{usize{}} : Result<usize>{synced};
                }
            );
            static_cast<void>(took("fsync", path, status.status(), Code::ok));
        }
        static_cast<void>(took("close", path, held->release(), Code::ok));
    }

    // An unlinked file stays whole until its last user leaves.
    void orphan()
    {
        if (handles_.size() > 5 || (!handles_.empty() && pick(2)))
        {
            auto handle = std::move(handles_.front());
            handles_.pop_front();
            read_from(*handle.held.node(), "unlinked", handle.data);
            static_cast<void>(took("close", "unlinked", handle.held.release(), Code::ok));
            return;
        }
        const auto path = existing(NodeType::regular);
        if (path.empty() || model.find(path)->links != 1)
        {
            return;
        }
        auto held = open(path);
        if (!held)
        {
            return;
        }
        const auto links = model.names.size();
        Handle handle{std::move(*held), model.find(path)->data};
        change("unlink", path, mount_->vfs->unlink(full(path)), Code::ok, [&](Model& next) { next.drop(path); });
        if (model.names.size() != links)
        {
            write_to(*handle.held.node(), "unlinked", handle.data);
            handles_.push_back(std::move(handle));
        }
    }

    void close_all()
    {
        while (!handles_.empty())
        {
            static_cast<void>(took("close", "unlinked", handles_.front().held.release(), Code::ok));
            handles_.pop_front();
        }
    }

    void list(const std::string& path)
    {
        auto held = open(path);
        if (!held)
        {
            return;
        }
        std::set<std::string> found;
        for (usize start = 0;;)
        {
            const auto page = held->node()->list_from(start);
            if (!took("list", path, page.status(), Code::ok))
            {
                return;
            }
            for (usize i = 0; i < page.value().count; ++i)
            {
                const auto& entry = page.value().entries[i];
                std::string name(entry.name.view());
                if (path.empty() && name == "lost+found")
                {
                    continue;
                }
                const auto* known = model.find(path.empty() ? name : path + '/' + name);
                CHECK((known && known->type == entry.metadata.type) || !doubts.empty());
                CHECK(found.insert(std::move(name)).second);
            }
            start += page.value().count;
            if (!page.value().count)
            {
                break;
            }
        }
        const auto wanted = model.children(path);
        for (const auto& name : wanted)
        {
            CHECK(found.contains(name) || doubted(path.empty() ? name : path + '/' + name, Code::not_found));
        }
        CHECK(found.size() == wanted.size() || !doubts.empty());
    }

    void step()
    {
        const auto choice = pick(100);
        if (choice < 17)
        {
            make(NodeType::regular);
        }
        else if (choice < 23)
        {
            make(NodeType::directory);
        }
        else if (choice < 28)
        {
            make(NodeType::symlink);
        }
        else if (choice < 34)
        {
            link();
        }
        else if (choice < 50)
        {
            rename();
        }
        else if (choice < 61)
        {
            remove();
        }
        else if (choice < 76)
        {
            stat();
        }
        else if (choice < 86)
        {
            file_call(0);
        }
        else if (choice < 90)
        {
            file_call(1);
        }
        else if (choice < 93)
        {
            file_call(2);
        }
        else if (choice < 94)
        {
            file_call(3);
        }
        else if (choice < 96)
        {
            list(directory());
        }
        else
        {
            orphan();
        }
    }

    void verify()
    {
        list("");
        for (const auto& [path, number] : model.names)
        {
            const auto& entry = model.inodes.at(number);
            if (entry.type == NodeType::directory)
            {
                list(path);
                continue;
            }
            auto held = open(path);
            if (!held)
            {
                continue;
            }
            if (entry.type == NodeType::regular)
            {
                read_from(*held->node(), path, entry.data);
                continue;
            }
            std::array<std::byte, 4096> target;
            const auto size = held->node()->read_link(target);
            if (took("readlink", path, size.status(), Code::ok))
            {
                CHECK(
                    size.value() == entry.data.size() && !std::memcmp(target.data(), entry.data.data(), size.value())
                );
            }
        }
    }

    // The tree as it is on the volume.
    void scan(const std::string& path, std::vector<std::string>& out)
    {
        auto held = mount_->vfs->resolve({}, full(path), FinalComponent::no_follow);
        CHECK(held);
        std::vector<std::pair<std::string, Metadata>> found;
        for (usize start = 0;;)
        {
            const auto page = held.value().node()->list_from(start);
            CHECK(page);
            for (usize i = 0; i < page.value().count; ++i)
            {
                const auto& entry = page.value().entries[i];
                found.emplace_back(entry.name.view(), entry.metadata);
            }
            start += page.value().count;
            if (!page.value().count)
            {
                break;
            }
        }
        for (const auto& [name, metadata] : found)
        {
            if (path.empty() && name == "lost+found")
            {
                continue;
            }
            const auto below = path.empty() ? name : path + '/' + name;
            auto line = below + '|' + std::to_string(int(metadata.type)) + '|';
            if (metadata.type == NodeType::symlink)
            {
                auto node = mount_->vfs->resolve({}, full(below), FinalComponent::no_follow);
                std::array<std::byte, 4096> target;
                const auto size = node ? node.value().node()->read_link(target) : Result<usize>{node.status()};
                CHECK(size);
                line.append(reinterpret_cast<const char*>(target.data()), size.value());
            }
            else
            {
                line += metadata.type == NodeType::directory ? "1" : std::to_string(metadata.link_count);
            }
            out.push_back(line);
            if (metadata.type == NodeType::directory)
            {
                scan(below, out);
            }
        }
    }

    // The difference to the state which comes closest.
    static void describe(const std::vector<Model>& states, const std::vector<std::string>& found)
    {
        std::vector<std::string> best;
        usize step{};
        for (usize i = 0; i < states.size(); ++i)
        {
            auto shape = states[i].shape();
            std::ranges::sort(shape);
            std::vector<std::string> lines, extra;
            std::ranges::set_difference(shape, found, std::back_inserter(lines));
            std::ranges::set_difference(found, shape, std::back_inserter(extra));
            std::ranges::for_each(lines, [](auto& line) { line.insert(0, "missing "); });
            std::ranges::for_each(extra, [&](auto& line) { lines.push_back("extra " + line); });
            if (!i || lines.size() < best.size())
            {
                best = lines;
                step = i;
            }
        }
        std::fprintf(stderr, "closest is state %zu of %zu\n", step, states.size());
        for (const auto& line : best)
        {
            std::fprintf(stderr, "  %s\n", line.c_str());
        }
    }

    // After a crash: the names of one state since the last sync, never a
    // mixture. A file nobody touched since then keeps its bytes.
    void recover(const std::vector<Model>& states)
    {
        std::vector<std::string> found;
        scan("", found);
        std::ranges::sort(found);
        const Model* match{};
        for (const auto& state : states)
        {
            auto shape = state.shape();
            std::ranges::sort(shape);
            if (shape == found)
            {
                match = &state;
            }
        }
        if (!match)
        {
            describe(states, found);
        }
        CHECK(match);
        model = *match;
        for (auto& [path, number] : model.names)
        {
            auto& entry = model.inodes.at(number);
            if (entry.type != NodeType::regular)
            {
                continue;
            }
            auto held = open(path);
            CHECK(held);
            std::string data;
            std::array<std::byte, 4096> buffer;
            for (;;)
            {
                const auto count = held->node()->read_chunk(data.size(), buffer);
                CHECK(count);
                if (!count.value())
                {
                    break;
                }
                data.append(reinterpret_cast<const char*>(buffer.data()), count.value());
            }
            // A name removed and made again shows its old or its new file.
            const bool known = std::ranges::any_of(
                states,
                [&](const Model& state)
                {
                    const auto at = state.names.find(path);
                    return at != state.names.end()
                           && (touched.contains(at->second) || state.inodes.at(at->second).data == data);
                }
            );
            context = path + ": " + std::to_string(data.size()) + " bytes, not " + std::to_string(entry.data.size());
            CHECK(known);
            entry.data = std::move(data);
        }
    }

private:
    struct Handle
    {
        PathReference held;
        std::string data;
    };

    std::mt19937 random_;
    std::string root_;
    Mount* mount_;
    std::deque<Handle> handles_;
};

void settle(Mount& mount, Worker& worker)
{
    worker.verify();
    worker.close_all();
    context = "sync";
    CHECK(mount.filesystem->sync());
    fsck(mount.disk.bytes);
}

void report(const char* name, const std::string& volume, const Counts& counts)
{
    usize calls{}, refused{};
    for (const auto& [key, value] : counts.calls)
    {
        calls += value;
    }
    for (const auto& [key, value] : counts.refused)
    {
        refused += value;
    }
    std::printf("PASS %-10s %-16s calls=%zu refused for space=%zu\n", name, volume.c_str(), calls, refused);
}

// Eviction: more names than node slots and more bytes than cache pages. Now
// and then no frame is left at all.
void churn(const Image& image, const std::string& volume, bool legacy, usize queue)
{
    Disk disk(image, queue);
    auto mount = std::make_unique<Mount>(disk);
    Worker worker(*mount, "", seed_base * 101 + 1);
    worker.legacy = legacy;
    worker.name_count = 60;
    for (unsigned round = 0; round < 6; ++round)
    {
        for (unsigned i = 0; i < 700; ++i)
        {
            worker.step();
        }
        if (round % 2)
        {
            worker.scarce = true;
            {
                const Hog hog(round == 1 ? 4 : 20);
                for (unsigned i = 0; i < 200; ++i)
                {
                    worker.step();
                }
            }
            worker.scarce = false;
        }
        settle(*mount, worker);
        worker.rebind(*(mount.reset(), mount = std::make_unique<Mount>(disk)));
    }
    worker.verify();
    CHECK(worker.model.names.size() > 200);
    report("churn", volume, worker.counts);
}

std::map<std::string, usize> refusals;

// A full volume with a few blocks or inodes free, again and again.
void full(const Image& image, const std::string& volume, bool legacy, bool inodes)
{
    Disk disk(image);
    auto mount = std::make_unique<Mount>(disk);
    Worker worker(*mount, "", seed_base * 103 + 2);
    worker.legacy = legacy;
    auto& model = worker.model;
    worker.name_count = 60;
    std::vector<std::string> fillers;
    unsigned serial{};
    const auto fill = [&]
    {
        for (;;)
        {
            const auto name = "fill-" + std::to_string(serial++);
            const auto made = mount->vfs->create("/mnt/" + name, NodeType::regular);
            context = name + ": " + std::string(made.message());
            if (!made)
            {
                CHECK(made.code() == Code::no_space);
                return;
            }
            model.names[name] = ++model.last;
            model.inodes[model.last] = {NodeType::regular, 1, {}};
            fillers.push_back(name);
            if (inodes)
            {
                continue;
            }
            auto held = worker.open(name);
            CHECK(held);
            auto& data = model.inodes[model.last].data;
            const std::string block(1024, 'f');
            // Ever smaller files, so that single blocks can be given back.
            const usize limit = fillers.size() < 30 ? 64 : 1;
            for (usize i = 0; i < limit; ++i)
            {
                usize at{};
                const auto written = held->node()->write_some(at, as_bytes(block), true);
                if (!written)
                {
                    CHECK(written.status().code() == Code::no_space);
                    return;
                }
                data.append(block, 0, written.value());
            }
        }
    };
    for (unsigned round = 0; round < 36; ++round)
    {
        fill();
        for (auto free = worker.pick(7); free && !fillers.empty(); --free)
        {
            if (model.find(fillers.back()) && model.find(fillers.back())->type == NodeType::regular)
            {
                context = "give back " + fillers.back();
                CHECK(mount->vfs->unlink("/mnt/" + fillers.back()));
                model.drop(fillers.back());
            }
            fillers.pop_back();
        }
        for (unsigned i = 0; i < 60; ++i)
        {
            worker.step();
            std::erase_if(fillers, [&](const auto& name) { return !model.find(name); });
        }
        settle(*mount, worker);
        if (round % 6 == 5)
        {
            worker.rebind(*(mount.reset(), mount = std::make_unique<Mount>(disk)));
        }
    }
    worker.verify();
    for (const auto& [name, count] : worker.counts.refused)
    {
        refusals[name] += count;
    }
    report(inodes ? "no inodes" : "full", volume, worker.counts);
}

// One I/O error at a random transfer. Everything after it says so, no name
// goes missing, and the next mount finds one of the states since the last sync.
void faults(const Image& image, const std::string& volume, bool legacy, usize queue)
{
    Disk disk(image, queue);
    auto mount = std::make_unique<Mount>(disk);
    Worker worker(*mount, "", seed_base * 107 + 3);
    worker.legacy = legacy;
    for (unsigned i = 0; i < 300; ++i)
    {
        worker.step();
    }
    usize triggered{};
    for (unsigned round = 0; round < 60; ++round)
    {
        worker.close_all();
        context = "sync before the fault";
        CHECK(mount->filesystem->sync());
        const auto synced = disk.bytes;
        worker.touched.clear();
        worker.doubts.clear();
        std::vector<Model> states{worker.model};
        if (round % 2)
        {
            // A cold mount reads more, so that lookups meet the error.
            worker.rebind(*(mount.reset(), mount = std::make_unique<Mount>(disk)));
        }
        disk.writes_only = round % 3 == 0;
        disk.countdown = worker.pick(round % 2 ? 60 : 240);
        for (unsigned i = 0; i < 400 && !disk.broken; ++i)
        {
            worker.step();
            states.push_back(worker.model);
        }
        triggered += disk.broken;
        for (unsigned i = 0; i < 30; ++i)
        {
            worker.step();
        }
        worker.close_all();
        disk.countdown = -1;
        mount.reset();
        if (legacy && disk.broken)
        {
            // Without a journal such a volume needs an offline check.
            disk.bytes = synced;
            worker.model = states.front();
        }
        const bool broken = disk.broken.exchange(false);
        mount = std::make_unique<Mount>(disk);
        worker.rebind(*mount);
        if (broken && !legacy)
        {
            std::ranges::move(worker.doubts, std::back_inserter(states));
            worker.recover(states);
        }
        settle(*mount, worker);
    }
    CHECK(triggered > 40);
    report("faults", volume, worker.counts);
}

// Hosted CPUs with a tree each and one directory for all of them.
void concurrent(const Image& image, const std::string& volume, bool legacy, usize queue, bool fault)
{
    constexpr unsigned cpus = 3, kept = 40;
    Disk disk(image, queue);
    auto mount = std::make_unique<Mount>(disk);
    CHECK(mount->vfs->create("/mnt/shared", NodeType::directory));
    const auto keep = [](unsigned i) { return "/mnt/shared/keep-" + std::to_string(i) + std::string(i * 3, 'k'); };
    for (unsigned i = 0; i < kept; ++i)
    {
        CHECK(mount->vfs->create(keep(i), NodeType::regular));
    }
    std::vector<std::unique_ptr<Worker>> workers;
    for (unsigned i = 0; i < cpus; ++i)
    {
        const auto root = "/w" + std::to_string(i);
        CHECK(mount->vfs->create("/mnt" + root, NodeType::directory));
        workers.push_back(std::make_unique<Worker>(*mount, root, seed_base * 109 + i));
        workers.back()->legacy = legacy;
        workers.back()->scarce = true;
    }
    CHECK(mount->filesystem->sync());
    std::vector<std::set<std::string>> own(cpus);
    std::atomic<unsigned> ready{}, running{cpus};
    std::vector<std::thread> threads;
    for (unsigned cpu = 0; cpu < cpus; ++cpu)
    {
        threads.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu current(static_cast<smp::CpuId>(cpu + 1));
                auto& worker = *workers[cpu];
                ++ready;
                while (ready != cpus)
                {
                    std::this_thread::yield();
                }
                const auto shared = [&](unsigned i)
                { return "/mnt/shared/c" + std::to_string(cpu) + '-' + std::to_string(i) + std::string(i * 4, 's'); };
                for (unsigned i = 0; i < 1000; ++i)
                {
                    worker.step();
                    const auto stay = keep(worker.pick(kept));
                    static_cast<void>(worker.took("stat", stay, mount->vfs->stat(stay).status(), Code::ok));
                    if (disk.broken)
                    {
                        continue; // These names have no list of doubts.
                    }
                    const auto from = shared(worker.pick(50)), to = shared(worker.pick(50));
                    const bool known = own[cpu].contains(from);
                    if (worker.pick(2))
                    {
                        if (worker.took(
                                "create",
                                from,
                                mount->vfs->create(from, NodeType::regular),
                                known ? Code::already_exists : Code::ok
                            ))
                        {
                            own[cpu].insert(from);
                        }
                    }
                    else if (
                        worker.took("rename", from, mount->vfs->rename(from, to), known ? Code::ok : Code::not_found)
                    )
                    {
                        own[cpu].erase(from);
                        own[cpu].insert(to);
                    }
                }
                CHECK(!smp::lock_violation_count(smp::current_cpu()));
                --running;
            }
        );
    }
    unsigned turn{};
    while (running)
    {
        {
            const Hog hog(turn % 3 ? 30 : 6);
            usleep(2000);
        }
        usleep(6000);
        if (fault && ++turn == 12)
        {
            disk.countdown = 50;
        }
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    if (disk.broken)
    {
        for (auto& worker : workers)
        {
            worker->close_all();
        }
        mount.reset();
        disk.broken = false;
        if (legacy)
        {
            return;
        }
        // The names of the last sync are the least that is left.
        mount = std::make_unique<Mount>(disk);
        for (unsigned i = 0; i < kept; ++i)
        {
            context = keep(i);
            CHECK(mount->vfs->stat(keep(i)));
        }
        CHECK(mount->filesystem->sync());
        fsck(disk.bytes);
    }
    else
    {
        disk.countdown = -1;
        for (unsigned cpu = 0; cpu < cpus; ++cpu)
        {
            workers[cpu]->scarce = false;
            workers[cpu]->verify();
            workers[cpu]->close_all();
            for (const auto& path : own[cpu])
            {
                context = path;
                CHECK(mount->vfs->stat(path));
            }
        }
        CHECK(mount->filesystem->sync());
        fsck(disk.bytes);
    }
    report(fault ? "cpus+fault" : "cpus", volume, workers[0]->counts);
}

void put32(Image& image, usize at, u32 value)
{
    for (usize i = 0; i < 4; ++i)
    {
        image[at + i] = std::byte(value >> (i * 8));
    }
}

u32 get32(const Image& image, usize at)
{
    u32 value{};
    for (usize i = 0; i < 4; ++i)
    {
        value |= std::to_integer<u32>(image[at + i]) << (i * 8);
    }
    return value;
}

struct Place
{
    usize inode{};
    std::vector<usize> blocks;
};

Place locate(Mount& mount, const std::string& path)
{
    auto& fs = *mount.filesystem;
    auto held = mount.vfs->resolve({}, path, FinalComponent::no_follow);
    CHECK(held);
    const auto number = static_cast<Ext4Node*>(held.value().node())->ino_;
    const auto record = fs.inode(number);
    CHECK(record);
    Place place{
        usize{fs.group_layout_[(number - 1) / fs.inodes_per_group_].table} * fs.block_size_
            + (number - 1) % fs.inodes_per_group_ * fs.inode_size_,
        {}
    };
    if (held.value().node()->query_metadata().value().type == NodeType::directory)
    {
        for (u32 i = 0; i < fs.directory_size(record.value()) / fs.block_size_; ++i)
        {
            const auto block = fs.map(record.value(), i, number);
            CHECK(block && block.value());
            place.blocks.push_back(usize{block.value()} * fs.block_size_);
        }
    }
    return place;
}

// Damage without a checksum to catch it: a name that exists is found or the
// answer is an error, and a search that met the damage does not say "missing".
void damage(const Image& image, const std::string& volume, bool indexed, bool checksums)
{
    Disk disk(image);
    constexpr unsigned names = 120;
    const auto name = [](unsigned i) { return "/mnt/d/name-" + std::to_string(i) + std::string(60, 'x'); };
    Place directory, empty;
    {
        Mount mount(disk);
        CHECK(mount.vfs->create("/mnt/d", NodeType::directory) && mount.vfs->create("/mnt/d/first", NodeType::regular));
        CHECK(mount.vfs->create({}, "/mnt/d/link", NodeType::symlink, 0777, 0, 0, "first"));
        for (unsigned i = 0; indexed && i < names; ++i)
        {
            CHECK(mount.vfs->create(name(i), NodeType::regular));
        }
        CHECK(mount.filesystem->sync());
        directory = locate(mount, "/mnt/d");
        empty = locate(mount, "/mnt/d/link");
        CHECK(!indexed || directory.blocks.size() > 4);
    }
    const auto clean = disk.bytes;
    usize found_damage{};
    const auto probe = [&](const std::string& what, const std::function<void(Image&)>& change, bool everything = false)
    {
        disk.bytes = clean;
        change(disk.bytes);
        CHECK(disk.bytes != clean);
        const auto damaged = disk.bytes;
        // One mount per name, since damage of the structure stops the mount.
        usize errors{};
        for (unsigned i = 0; i < (indexed ? names : 1); ++i)
        {
            Mount mount(disk, false);
            for (const auto& path : {indexed ? name(i) : std::string("/mnt/d/first"), std::string("/mnt/d/absent")})
            {
                const auto status = mount.vfs->stat(path).status();
                context = what + ' ' + path + ": " + std::string(status.message());
                CHECK(status ? !path.ends_with("absent") : status.code() == Code::io_error || path.ends_with("absent"));
                CHECK(status || status.code() == Code::io_error || status.code() == Code::not_found);
                CHECK(!everything || status.code() == Code::io_error);
                errors += status.code() == Code::io_error;
            }
        }
        context = what;
        CHECK(errors && disk.bytes == damaged);
        found_damage += errors;
    };
    const auto root = directory.blocks[0];
    if (checksums)
    {
        probe("leaf checksum", [&](Image& bytes) { bytes[directory.blocks[1] + 9] ^= std::byte{1}; });
        probe("index checksum", [&](Image& bytes) { bytes[root + 44] ^= std::byte{1}; }, true);
        // The same mount finds every name once the medium reads well again.
        disk.bytes = clean;
        Mount mount(disk);
        std::set<unsigned> lost;
        disk.bytes[directory.blocks[2] + 9] ^= std::byte{1};
        for (unsigned i = 0; i < names; ++i)
        {
            const auto status = mount.vfs->stat(name(i)).status();
            context = "transient damage: " + std::string(status.message());
            CHECK(status || status.code() == Code::io_error);
            if (!status)
            {
                lost.insert(i);
            }
        }
        CHECK(!lost.empty() && lost.size() < names);
        disk.bytes = clean;
        for (const auto i : lost)
        {
            CHECK(mount.vfs->stat(name(i)));
        }
    }
    else
    {
        probe("dot name", [&](Image& bytes) { bytes[root + 8] = std::byte{'x'}; }, true);
        probe("parent inode", [&](Image& bytes) { put32(bytes, root + 12, 0); }, true);
        probe("record length", [&](Image& bytes) { bytes[root + 4] = bytes[root + 5] = std::byte{}; }, true);
        probe("directory size", [&](Image& bytes) { put32(bytes, directory.inode + 4, 0); }, true);
        if (indexed)
        {
            probe("index order", [&](Image& bytes) { put32(bytes, root + 40, 0xfffffff0); }, true);
            probe("index target", [&](Image& bytes) { put32(bytes, root + 44, 0xffff); }, true);
            probe("index to itself", [&](Image& bytes) { put32(bytes, root + 44, 0); }, true);
            probe(
                "index flag without the feature",
                [&](Image& bytes) { put32(bytes, 1024 + 92, get32(bytes, 1024 + 92) & ~0x20u); },
                true
            );
            probe("leaf name length", [&](Image& bytes) { bytes[directory.blocks[1] + 6] = std::byte{}; });
        }
        else
        {
            probe("inode of a name", [&](Image& bytes) { put32(bytes, root + 24, 0xffffff); }, true);
            probe("empty name", [&](Image& bytes) { bytes[root + 30] = std::byte{}; }, true);
            disk.bytes = clean;
            put32(disk.bytes, empty.inode + 4, 0);
            Mount mount(disk, false);
            context = "empty symbolic link";
            CHECK(mount.vfs->stat("/mnt/d/link").status().code() == Code::io_error);
        }
    }
    std::printf("PASS damage     %-14s errors=%zu\n", volume.c_str(), found_damage);
}

// Every single read of a cold walk fails once.
void read_errors(const Image& image, const std::string& volume, bool legacy)
{
    Disk disk(image);
    {
        Mount mount(disk);
        CHECK(mount.vfs->create("/mnt/a", NodeType::directory) && mount.vfs->create("/mnt/a/b", NodeType::directory));
        CHECK(mount.vfs->create({}, "/mnt/link", NodeType::symlink, 0777, 0, 0, "a/b/" + std::string(60, 'f')));
        CHECK(mount.vfs->create("/mnt/a/b/" + std::string(60, 'f'), NodeType::regular));
        CHECK(mount.vfs->create("/mnt/other", NodeType::regular) && mount.filesystem->sync());
    }
    usize errors{};
    for (const bool writable : {false, true})
    {
        for (usize fail = 0;; ++fail)
        {
            Mount mount(disk, writable);
            disk.countdown = static_cast<i64>(fail);
            const auto status = mount.vfs->stat("/mnt/link").status();
            context = "read " + std::to_string(fail) + ": " + std::string(status.message());
            CHECK(status.ok() == !disk.broken && (status || status.code() == Code::io_error));
            disk.countdown = -1;
            if (!disk.broken.exchange(false))
            {
                break;
            }
            ++errors;
            for (const auto* path : {"/mnt/other", "/mnt/link", "/mnt/absent"})
            {
                const auto after = mount.vfs->stat(path).status();
                const bool absent = std::string_view(path) == "/mnt/absent";
                context = std::string("after the error ") + path;
                // Without a journal the other files stay readable.
                CHECK(after.code() == (!legacy ? Code::io_error : absent ? Code::not_found : Code::ok));
            }
        }
    }
    CHECK(errors > 10);
    std::printf("PASS read error %-14s errors=%zu\n", volume.c_str(), errors);
}

// No node slot and no frame left: "no memory", and nothing remembers it.
void no_memory(const Image& image, const std::string& volume)
{
    constexpr unsigned names = 260;
    Disk disk(image);
    Mount mount(disk);
    const auto name = [](unsigned i) { return "/mnt/m" + std::to_string(i); };
    for (unsigned i = 0; i < names; ++i)
    {
        CHECK(mount.vfs->create(name(i), NodeType::regular));
    }
    CHECK(mount.filesystem->sync());
    unsigned refused{};
    {
        const Hog hog(0);
        std::vector<PathReference> held;
        for (unsigned i = 0; i < names; ++i)
        {
            auto found = mount.vfs->resolve({}, name(i));
            context = name(i) + ": " + std::string(found.status().message());
            CHECK(found || found.status().code() == Code::no_memory);
            if (found)
            {
                held.push_back(std::move(found).value());
            }
            else
            {
                ++refused;
            }
        }
        CHECK(refused);
    }
    for (unsigned i = 0; i < names; ++i)
    {
        CHECK(mount.vfs->stat(name(i)));
    }
    std::printf("PASS no memory  %-14s refused=%u\n", volume.c_str(), refused);
}

// Names of one hash, for the legacy hash after 240 times 'c'. They fill
// several leaves, whose index entries then all have the same key.
constexpr std::array collisions{"dynfOJ", "gYUMRM", "iQxF9J", "oLJBag", "pkEgSv", "pPBVQX", "qSXLQH", "r9XIrI",
                                "rHztiS", "s9tM6c", "t9dxuF", "vhx-MB", "vhD0qM", "wLomyG", "zGluVe", "0rZzJr",
                                "1RctKd", "269x-O", "2Hjhb9", "3AvauQ", "4KF6QV", "75ZAJq", "9PtRId", "BfP7Hc"};

void equal_hashes(const Image& image)
{
    Disk disk(image);
    Mount mount(disk);
    CHECK(mount.vfs->create("/mnt/d", NodeType::directory));
    const auto name = [](usize i) { return "/mnt/d/" + std::string(240, 'c') + collisions[i]; };
    const auto check = [&](usize count, const std::function<bool(usize)>& present)
    {
        for (usize i = 0; i < count; ++i)
        {
            context = "equal hash " + std::to_string(i) + " of " + std::to_string(count);
            CHECK(mount.vfs->stat(name(i)).status().code() == (present(i) ? Code::ok : Code::not_found));
        }
    };
    for (usize i = 0; i < collisions.size(); ++i)
    {
        CHECK(mount.vfs->stat(name(i)).status().code() == Code::not_found);
        CHECK(mount.vfs->create(name(i), NodeType::regular));
        CHECK(mount.vfs->create("/mnt/d/" + std::string(200, 'o') + std::to_string(i), NodeType::regular));
        check(i + 1, [](usize) { return true; });
        CHECK(mount.vfs->create(name(i / 2), NodeType::regular).code() == Code::already_exists);
    }
    CHECK(mount.filesystem->sync());
    fsck(disk.bytes);
    for (usize i = 0; i < collisions.size(); i += 2)
    {
        context = "remove an equal hash";
        CHECK(i % 4 ? mount.vfs->unlink(name(i)) : mount.vfs->rename(name(i), "/mnt/moved" + std::to_string(i)));
    }
    check(collisions.size(), [](usize i) { return i % 2 == 1; });
    CHECK(mount.filesystem->sync());
    fsck(disk.bytes);
    std::puts("PASS equal hashes across several leaves are all found");
}
} // namespace

int main(int argc, char** argv)
{
    CHECK(argc == 3);
    work_directory = argv[1];
    seed_base = static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10));
    // A call that waits for ever must not hold up the suite.
    alarm(600);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const auto image = [](const std::string& name)
    { return load(work_directory + '/' + name.substr(0, name.find('+')) + ".img"); };

    equal_hashes(image("legacy-hash"));
    for (const std::string volume : {"no-journal", "checksums"})
    {
        read_errors(image(volume), volume, volume == "no-journal");
        no_memory(image(volume), volume);
    }
    damage(image("no-journal"), "no-journal", false, false);
    damage(image("plain-journal"), "plain-journal", true, false);
    damage(image("checksums"), "checksums", true, true);
    testing::ext4_clock::set({{1'700'000'000, 0}, {12345678, 7}, 3, time::RealtimeOrigin::boot_rtc});
    for (const std::string volume :
         {"no-journal", "no-journal+times", "plain-journal", "checksums+times", "inline-data", "large-blocks"})
    {
        const bool legacy = volume.starts_with("no-journal");
        const usize queue = volume == "checksums+times" ? 4 : 0;
        timestamps = volume.ends_with("+times") ? Ext4TimestampPolicy::relatime : Ext4TimestampPolicy::unqualified;
        churn(image(volume), volume, legacy, queue);
        full(image(volume), volume, legacy, false);
        faults(image(volume), volume, legacy, queue);
        concurrent(image(volume), volume, legacy, queue, false);
        concurrent(image(volume), volume, legacy, queue, true);
    }
    timestamps = Ext4TimestampPolicy::unqualified;
    full(image("few-inodes"), "few-inodes", false, true);
    full(image("few-inodes-plain"), "no-journal", true, true);
    for (const auto* name : {"create", "mkdir", "symlink", "write", "link", "rename"})
    {
        context = std::string("refusals of ") + name;
        CHECK(refusals[name]);
        std::printf("refused for space: %s=%zu\n", name, refusals[name]);
    }
}
