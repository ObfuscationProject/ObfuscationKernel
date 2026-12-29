#include "ok/fs/sysfs.hpp"

namespace ok::fs
{
namespace
{
using AttributeKind = CpuSysFileSystem::AttributeKind;
constexpr std::array<std::string_view, CpuSysFileSystem::attribute_count>
    attribute_names{"kernel_max", "possible", "present", "online", "offline"};
constexpr std::array<std::string_view, 16> cpu_names{
    "cpu0",
    "cpu1",
    "cpu2",
    "cpu3",
    "cpu4",
    "cpu5",
    "cpu6",
    "cpu7",
    "cpu8",
    "cpu9",
    "cpu10",
    "cpu11",
    "cpu12",
    "cpu13",
    "cpu14",
    "cpu15"
};
static_assert(cpu_names.size() == smp::max_cpus);
// Linux reports a page for every sysfs attribute.
constexpr usize attribute_size = 4096;
// Fixed inodes: the directories, the five attributes, then cpuN/ and cpuN/online.
constexpr u64 root_inode = 1, devices_inode = 2, system_inode = 3, cpu_inode = 4, attribute_inode = 5;
constexpr u64 cpu_directory_inode = 16, cpu_online_inode = 32;

// Fixed epoch timestamps with kernel provenance; the VFS supplies the device.
void kernel_attributes(FileAttributes& attributes, u64 inode)
{
    attributes.inode = inode;
    attributes.mark(Attribute::inode);
    attributes.mark(Attribute::blocks512);
    for (auto* time : {&attributes.access, &attributes.modification, &attributes.change})
    {
        *time = {.seconds = 0, .nanoseconds = 0, .source = TimestampSource::kernel_fixed};
    }
    attributes.mark(Attribute::access_time);
    attributes.mark(Attribute::modification_time);
    attributes.mark(Attribute::change_time);
}

// Two links plus one for each subdirectory's "..", as on Linux.
Metadata directory_metadata(u64 inode, u32 mode, u32 subdirectories)
{
    Metadata result{
        .type = NodeType::directory,
        .size = 0,
        .mode = mode_for(NodeType::directory, mode),
        .uid = 0,
        .gid = 0,
        .link_count = 2 + subdirectories,
        .block_size = metadata_block_size,
        .blocks = 0
    };
    kernel_attributes(result.attributes, inode);
    return result;
}

u32 count(u32 mask)
{
    u32 total = 0;
    for (; mask; mask &= mask - 1)
    {
        ++total;
    }
    return total;
}

// Strict "cpuN": no sign, no leading zero, below max_cpus.
bool cpu_index(std::string_view name, u16& index)
{
    for (usize cpu = 0; cpu < cpu_names.size(); ++cpu)
    {
        if (cpu_names[cpu] == name)
        {
            index = static_cast<u16>(cpu);
            return true;
        }
    }
    return false;
}
} // namespace

std::string_view CpuSysFileSystem::Directory::name() const
{
    switch (kind_)
    {
        case DirectoryKind::root:
            return "/";
        case DirectoryKind::devices:
            return "devices";
        case DirectoryKind::system:
            return "system";
        case DirectoryKind::cpu:
            return "cpu";
        case DirectoryKind::cpu_n:
            break;
    }
    return cpu_names[index_ < cpu_names.size() ? index_ : 0];
}

Metadata CpuSysFileSystem::Directory::metadata() const
{
    switch (kind_)
    {
        case DirectoryKind::root:
        {
            auto result = directory_metadata(root_inode, 0755, 1);
            result.provider.type = ProviderType::sysfs;
            return result;
        }
        case DirectoryKind::devices:
            return directory_metadata(devices_inode, 0755, 1);
        case DirectoryKind::system:
            return directory_metadata(system_inode, 0755, 1);
        case DirectoryKind::cpu:
            return directory_metadata(cpu_inode, 0755, count(owner_.view().present));
        case DirectoryKind::cpu_n:
            break;
    }
    return directory_metadata(cpu_directory_inode + index_, 0555, 0);
}

// /sys/devices/system/cpu (its attributes and one directory per CPU) fits one page.
static_assert(CpuSysFileSystem::attribute_count + smp::max_cpus <= directory_listing_capacity);

Result<DirectoryListing> CpuSysFileSystem::Directory::list(DirectoryReadIntent) const
{
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    auto add = [&](const Node& node) -> Status
    {
        auto& entry = listing.entries[listing.count++];
        entry.metadata = node.metadata();
        return entry.name.assign(node.name());
    };
    Status status{};
    switch (kind_)
    {
        case DirectoryKind::root:
            status = add(owner_.devices_);
            for (const auto* part : {&owner_.class_dir_, &owner_.dev_dir_, &owner_.bus_dir_})
            {
                if (status && part->present())
                {
                    status = add(*part);
                }
            }
            break;
        case DirectoryKind::devices:
            status = add(owner_.system_);
            for (const auto& part : owner_.bus_roots_)
            {
                if (status && part.present())
                {
                    status = add(part);
                }
            }
            break;
        case DirectoryKind::system:
            status = add(owner_.cpu_);
            break;
        case DirectoryKind::cpu:
            for (const auto& attribute : owner_.attributes_)
            {
                if (status)
                {
                    status = add(attribute);
                }
            }
            for (u16 cpu = 0; cpu < smp::max_cpus; ++cpu)
            {
                if (status && owner_.present(cpu))
                {
                    status = add(owner_.cpus_[cpu]);
                }
            }
            break;
        case DirectoryKind::cpu_n:
            if (index_ != 0)
            {
                status = add(owner_.cpu_online_[index_]);
            }
            break;
    }
    if (!status)
    {
        return status;
    }
    return result;
}

FixedString<96> CpuSysFileSystem::Directory::path() const
{
    FixedString<96> text;
    auto append = [&](std::string_view part)
    {
        static_cast<void>(text.append('/'));
        for (char value : part)
        {
            static_cast<void>(text.append(value));
        }
    };
    if (kind_ == DirectoryKind::root)
    {
        return text;
    }
    append("devices");
    if (kind_ == DirectoryKind::devices)
    {
        return text;
    }
    append("system");
    if (kind_ == DirectoryKind::system)
    {
        return text;
    }
    append("cpu");
    if (kind_ == DirectoryKind::cpu)
    {
        return text;
    }
    append(name());
    return text;
}

// Relative to `root` when it is this directory or one of its ancestors here.
Result<PathString> CpuSysFileSystem::Directory::directory_path(const Node& root) const
{
    const Directory* base = nullptr;
    for (const auto* candidate : {&owner_.root_, &owner_.devices_, &owner_.system_, &owner_.cpu_})
    {
        if (&root == candidate)
        {
            base = candidate;
        }
    }
    if (&root == this)
    {
        base = this;
    }
    if (!base)
    {
        return Status::not_found("directory is outside this root");
    }
    const auto full = path();
    const auto prefix = base->path();
    if (full.view().substr(0, prefix.view().size()) != prefix.view())
    {
        return Status::not_found("directory is outside this root");
    }
    PathString relative;
    if (auto status = relative.assign(full.view().substr(prefix.view().size())); !status)
    {
        return status;
    }
    return relative;
}

Node* CpuSysFileSystem::Directory::lookup(std::string_view child)
{
    switch (kind_)
    {
        case DirectoryKind::root:
            if (child == "devices")
            {
                return &owner_.devices_;
            }
            if (child == "..")
            {
                return this;
            }
            for (auto* part : {&owner_.class_dir_, &owner_.dev_dir_, &owner_.bus_dir_})
            {
                if (part->present() && part->name() == child)
                {
                    return part;
                }
            }
            return nullptr;
        case DirectoryKind::devices:
            if (child == "system")
            {
                return &owner_.system_;
            }
            if (child == "..")
            {
                return &owner_.root_;
            }
            for (auto& part : owner_.bus_roots_)
            {
                if (part.present() && part.name() == child)
                {
                    return &part;
                }
            }
            return nullptr;
        case DirectoryKind::system:
            return child == "cpu" ? &owner_.cpu_ : child == ".." ? &owner_.devices_ : nullptr;
        case DirectoryKind::cpu:
        {
            if (child == "..")
            {
                return &owner_.system_;
            }
            for (auto& attribute : owner_.attributes_)
            {
                if (attribute.name() == child)
                {
                    return &attribute;
                }
            }
            u16 index{};
            return cpu_index(child, index) && owner_.present(index) ? &owner_.cpus_[index] : nullptr;
        }
        case DirectoryKind::cpu_n:
            if (child == "..")
            {
                return &owner_.cpu_;
            }
            return index_ != 0 && child == "online" ? &owner_.cpu_online_[index_] : nullptr;
    }
    return nullptr;
}

std::string_view CpuSysFileSystem::Attribute::name() const
{
    return kind_ == AttributeKind::cpu_online ? "online" : attribute_names[static_cast<usize>(kind_)];
}

Metadata CpuSysFileSystem::Attribute::metadata() const
{
    const bool control = kind_ == AttributeKind::cpu_online;
    Metadata result{
        .type = NodeType::regular,
        .size = attribute_size,
        .mode = mode_for(NodeType::regular, control ? 0644u : 0444u),
        .uid = 0,
        .gid = 0,
        .link_count = 1,
        .block_size = metadata_block_size,
        .blocks = 0
    };
    kernel_attributes(
        result.attributes,
        control ? cpu_online_inode + index_ : attribute_inode + static_cast<u64>(kind_)
    );
    return result;
}

CpuList CpuSysFileSystem::Attribute::content() const
{
    const auto view = owner_.view();
    switch (kind_)
    {
        case AttributeKind::kernel_max:
        {
            CpuList list{};
            constexpr auto text = std::string_view{"15\n"};
            static_assert(smp::max_cpus == 16, "kernel_max is the highest possible CPU number");
            for (char value : text)
            {
                list.text[list.size++] = value;
            }
            return list;
        }
        case AttributeKind::possible:
        case AttributeKind::present:
            return cpulist(view.present);
        case AttributeKind::online:
            return cpulist(view.online & view.present);
        case AttributeKind::offline:
            return cpulist(view.present & ~view.online);
        case AttributeKind::cpu_online:
            break;
    }
    CpuList list{};
    list.text[list.size++] = (view.online & (u32{1} << index_)) != 0 ? '1' : '0';
    list.text[list.size++] = '\n';
    return list;
}

Result<FileBuffer> CpuSysFileSystem::Attribute::read(usize offset, usize count) const
{
    const auto text = content();
    FileBuffer bytes{};
    for (usize i = offset; i < text.size && bytes.size < count && bytes.size < bytes.data.size(); ++i)
    {
        bytes.data[bytes.size++] = static_cast<std::byte>(text.text[i]);
    }
    return bytes;
}

// Writes reach the hotplug service through the open description; a node
// write is never a CPU request.
Status CpuSysFileSystem::Attribute::write(usize, std::span<const std::byte>)
{
    if (kind_ == AttributeKind::cpu_online)
    {
        return Status::unsupported("CPU online writes go through the hotplug service");
    }
    return Status::denied("sysfs attribute is read-only");
}

ControlNode CpuSysFileSystem::Attribute::control_node() const
{
    if (kind_ == AttributeKind::cpu_online)
    {
        return {.kind = ControlNodeKind::cpu_online, .index = index_};
    }
    return {.kind = ControlNodeKind::attribute};
}

// The device part of sysfs (docs/modules/module-files.md, GPU plan K2 row
// 16): what libdrm's drmGetDevice2 and Mesa's loader read to find a DRM
// device from its node, served from the module file table.
namespace
{
using Kind = CpuSysFileSystem::PartKind;
constexpr std::array<std::string_view, CpuSysFileSystem::bus_count> bus_names{"pci", "virtio", "platform"};
constexpr std::array<std::string_view, CpuSysFileSystem::bus_count> bus_roots{"pci0000:00", "virtio", "platform"};
constexpr std::array<std::string_view, CpuSysFileSystem::device_attribute_count>
    device_attribute_names{"vendor", "device", "subsystem_vendor", "subsystem_device", "revision", "class", "uevent"};
constexpr std::array<std::string_view, CpuSysFileSystem::node_attribute_count> node_attribute_names{"dev", "uevent"};
constexpr u64 part_inode_base = 0x1000;

template <usize N>
void hex(FixedString<N>& text, u32 value, usize digits, bool upper = false)
{
    const char* table = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (usize digit = digits; digit-- > 0;)
    {
        static_cast<void>(text.append(table[(value >> (4 * digit)) & 0xf]));
    }
}

template <usize N>
void decimal(FixedString<N>& text, u32 value)
{
    char digits[10];
    usize count = 0;
    do
    {
        digits[count++] = static_cast<char>('0' + value % 10);
    } while ((value /= 10) != 0);
    while (count)
    {
        static_cast<void>(text.append(digits[--count]));
    }
}

template <usize N>
void put(FixedString<N>& text, std::string_view value)
{
    static_cast<void>(text.append(value));
}
} // namespace

bool CpuSysFileSystem::DevicePart::present() const
{
    if (!owner_)
    {
        return false;
    }
    auto& table = *owner_->modules_;
    switch (kind_)
    {
        case Kind::class_dir:
        case Kind::class_drm_dir:
        case Kind::dev_dir:
        case Kind::dev_char_dir:
        case Kind::bus_dir:
            // Present once a module described a device (the CPU part alone
            // stays as it was).
            for (u16 region = 0; region < region_count; ++region)
            {
                if (table.sysfs_region(region).used)
                {
                    return true;
                }
            }
            return false;
        case Kind::bus_type_dir:
        case Kind::bus_root_dir:
            for (u16 region = 0; region < region_count; ++region)
            {
                const auto view = table.sysfs_region(region);
                if (view.used && static_cast<u16>(view.device.bus) == index_)
                {
                    return true;
                }
            }
            return false;
        case Kind::device_dir:
        case Kind::device_subsystem:
        case Kind::drm_dir:
            return table.sysfs_region(index_).used;
        case Kind::device_attr:
        {
            const auto view = table.sysfs_region(index_ / 8);
            // The PCI identity is a PCI (or virtio) device's; uevent is every bus's.
            return view.used && (index_ % 8 == 6 || view.device.bus != ModuleBus::platform);
        }
        case Kind::node_dir:
        case Kind::node_device:
        case Kind::node_subsystem:
        case Kind::class_link:
        case Kind::char_link:
        case Kind::node_attr:
        {
            const auto node = table.node(kind_ == Kind::node_attr ? index_ / 2 : index_);
            return node.used && table.sysfs_region(node.region).used;
        }
    }
    return false;
}

bool CpuSysFileSystem::DevicePart::directory() const
{
    switch (kind_)
    {
        case Kind::device_attr:
        case Kind::node_attr:
        case Kind::device_subsystem:
        case Kind::node_device:
        case Kind::node_subsystem:
        case Kind::class_link:
        case Kind::char_link:
            return false;
        default:
            return true;
    }
}

std::string_view CpuSysFileSystem::DevicePart::name() const
{
    if (!owner_)
    {
        return {};
    }
    auto& table = *owner_->modules_;
    switch (kind_)
    {
        case Kind::class_dir:
            return "class";
        case Kind::class_drm_dir:
            return "drm";
        case Kind::dev_dir:
            return "dev";
        case Kind::dev_char_dir:
            return "char";
        case Kind::bus_dir:
            return "bus";
        case Kind::bus_type_dir:
            return bus_names[index_ % bus_count];
        case Kind::bus_root_dir:
            return bus_roots[index_ % bus_count];
        case Kind::device_dir:
            return table.sysfs_region(index_).device.name;
        case Kind::device_attr:
            return device_attribute_names[index_ % 8 % device_attribute_count];
        case Kind::device_subsystem:
        case Kind::node_subsystem:
            return "subsystem";
        case Kind::drm_dir:
            return "drm";
        case Kind::node_dir:
        case Kind::class_link:
            return table.node_name(index_);
        case Kind::node_attr:
            return node_attribute_names[index_ % 2];
        case Kind::node_device:
            return "device";
        case Kind::char_link:
            return table.node_number(index_);
    }
    return {};
}

FixedString<128> CpuSysFileSystem::DevicePart::path() const
{
    FixedString<128> text;
    if (!owner_)
    {
        return text;
    }
    auto& table = *owner_->modules_;
    const auto device_path = [&](u16 region)
    {
        const auto view = table.sysfs_region(region);
        put(text, "/devices/");
        put(text, bus_roots[static_cast<usize>(view.device.bus) % bus_count]);
        put(text, "/");
        put(text, view.device.name);
    };
    switch (kind_)
    {
        case Kind::class_dir:
            put(text, "/class");
            break;
        case Kind::class_drm_dir:
            put(text, "/class/drm");
            break;
        case Kind::dev_dir:
            put(text, "/dev");
            break;
        case Kind::dev_char_dir:
            put(text, "/dev/char");
            break;
        case Kind::bus_dir:
            put(text, "/bus");
            break;
        case Kind::bus_type_dir:
            put(text, "/bus/");
            put(text, bus_names[index_ % bus_count]);
            break;
        case Kind::bus_root_dir:
            put(text, "/devices/");
            put(text, bus_roots[index_ % bus_count]);
            break;
        case Kind::device_dir:
            device_path(index_);
            break;
        case Kind::device_attr:
            device_path(index_ / 8);
            put(text, "/");
            put(text, name());
            break;
        case Kind::device_subsystem:
            device_path(index_);
            put(text, "/subsystem");
            break;
        case Kind::drm_dir:
            device_path(index_);
            put(text, "/drm");
            break;
        case Kind::node_dir:
        case Kind::node_device:
        case Kind::node_subsystem:
        case Kind::node_attr:
        {
            const u16 node = kind_ == Kind::node_attr ? index_ / 2 : index_;
            device_path(table.node(node).region);
            put(text, "/drm/");
            put(text, table.node_name(node));
            if (kind_ != Kind::node_dir)
            {
                put(text, "/");
                put(text, name());
            }
            break;
        }
        case Kind::class_link:
            put(text, "/class/drm/");
            put(text, name());
            break;
        case Kind::char_link:
            put(text, "/dev/char/");
            put(text, name());
            break;
    }
    return text;
}

// An attribute's content or a symlink's target.
FixedString<128> CpuSysFileSystem::DevicePart::text() const
{
    FixedString<128> text;
    if (!owner_ || !present())
    {
        return text;
    }
    auto& table = *owner_->modules_;
    switch (kind_)
    {
        case Kind::device_attr:
        {
            const auto view = table.sysfs_region(index_ / 8);
            const auto& device = view.device;
            switch (index_ % 8)
            {
                case 0:
                    put(text, "0x");
                    hex(text, device.vendor, 4);
                    break;
                case 1:
                    put(text, "0x");
                    hex(text, device.device, 4);
                    break;
                case 2:
                    put(text, "0x");
                    hex(text, device.subsystem_vendor, 4);
                    break;
                case 3:
                    put(text, "0x");
                    hex(text, device.subsystem_device, 4);
                    break;
                case 4:
                    put(text, "0x");
                    hex(text, device.revision, 2);
                    break;
                case 5:
                    put(text, "0x");
                    hex(text, device.class_code, 6);
                    break;
                default:
                    put(text, "DRIVER=");
                    put(text, device.driver);
                    put(text, "\n");
                    if (device.bus == ModuleBus::platform)
                    {
                        put(text, "MODALIAS=platform:");
                        put(text, device.name);
                        break;
                    }
                    put(text, "PCI_CLASS=");
                    hex(text, device.class_code, device.class_code > 0xfffff ? 6 : 5, true);
                    put(text, "\nPCI_ID=");
                    hex(text, device.vendor, 4, true);
                    put(text, ":");
                    hex(text, device.device, 4, true);
                    put(text, "\nPCI_SUBSYS_ID=");
                    hex(text, device.subsystem_vendor, 4, true);
                    put(text, ":");
                    hex(text, device.subsystem_device, 4, true);
                    if (device.bus == ModuleBus::pci)
                    {
                        put(text, "\nPCI_SLOT_NAME=");
                        put(text, device.name);
                    }
                    break;
            }
            put(text, "\n");
            break;
        }
        case Kind::node_attr:
        {
            const auto node = table.node(index_ / 2);
            if (index_ % 2 == 0)
            {
                decimal(text, node.major);
                put(text, ":");
                decimal(text, node.minor);
                put(text, "\n");
                break;
            }
            put(text, "MAJOR=");
            decimal(text, node.major);
            put(text, "\nMINOR=");
            decimal(text, node.minor);
            put(text, "\nDEVNAME=");
            if (node.directory >= 0)
            {
                put(text, table.directory_name(static_cast<u16>(node.directory)));
                put(text, "/");
            }
            put(text, node.name.view());
            put(text, "\nDEVTYPE=drm_minor\n");
            break;
        }
        case Kind::device_subsystem:
            put(text, "../../../bus/");
            put(text, bus_names[static_cast<usize>(table.sysfs_region(index_).device.bus) % bus_count]);
            break;
        case Kind::node_device:
            put(text, "../../../");
            put(text, table.sysfs_region(table.node(index_).region).device.name);
            break;
        case Kind::node_subsystem:
            put(text, "../../../../../class/drm");
            break;
        case Kind::class_link:
        case Kind::char_link:
        {
            const auto view = table.sysfs_region(table.node(index_).region);
            put(text, "../../devices/");
            put(text, bus_roots[static_cast<usize>(view.device.bus) % bus_count]);
            put(text, "/");
            put(text, view.device.name);
            put(text, "/drm/");
            put(text, table.node_name(index_));
            break;
        }
        default:
            break;
    }
    return text;
}

Metadata CpuSysFileSystem::DevicePart::metadata() const
{
    const u64 inode = part_inode_base + static_cast<u64>(kind_) * 256 + index_;
    if (directory())
    {
        Metadata result{
            .type = NodeType::directory,
            .size = 0,
            .mode = mode_for(NodeType::directory, 0755u),
            .uid = 0,
            .gid = 0,
            .link_count = 2,
            .block_size = metadata_block_size,
            .blocks = 0
        };
        kernel_attributes(result.attributes, inode);
        return result;
    }
    const bool link = kind_ != Kind::device_attr && kind_ != Kind::node_attr;
    Metadata result{
        .type = link ? NodeType::symlink : NodeType::regular,
        .size = link ? text().view().size() : attribute_size,
        .mode = link ? mode_for(NodeType::symlink, 0777u) : mode_for(NodeType::regular, 0444u),
        .uid = 0,
        .gid = 0,
        .link_count = 1,
        .block_size = metadata_block_size,
        .blocks = 0
    };
    kernel_attributes(result.attributes, inode);
    return result;
}

Result<FileBuffer> CpuSysFileSystem::DevicePart::read(usize offset, usize count) const
{
    if (directory())
    {
        return Status::is_directory("sysfs directory");
    }
    if (!present())
    {
        return Status::not_found("sysfs device node was withdrawn");
    }
    const auto content = text();
    FileBuffer bytes{};
    for (usize i = offset; i < content.view().size() && bytes.size < count && bytes.size < bytes.data.size(); ++i)
    {
        bytes.data[bytes.size++] = static_cast<std::byte>(content.view()[i]);
    }
    return bytes;
}

ControlNode CpuSysFileSystem::DevicePart::control_node() const
{
    return kind_ == Kind::device_attr || kind_ == Kind::node_attr ? ControlNode{.kind = ControlNodeKind::attribute}
                                                                  : ControlNode{};
}

Result<DirectoryListing> CpuSysFileSystem::DevicePart::list(DirectoryReadIntent) const
{
    if (!directory())
    {
        return Status::not_directory("sysfs attribute");
    }
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    auto add = [&](const Node& node) -> Status
    {
        if (listing.count == listing.entries.size())
        {
            return Status::success();
        }
        const auto* part = static_cast<const DevicePart*>(&node);
        if (!part->present())
        {
            return Status::success();
        }
        auto& entry = listing.entries[listing.count++];
        entry.metadata = node.metadata();
        return entry.name.assign(node.name());
    };
    auto& owner = *owner_;
    auto& table = *owner.modules_;
    Status status{};
    switch (kind_)
    {
        case Kind::class_dir:
            status = add(owner.class_drm_dir_);
            break;
        case Kind::dev_dir:
            status = add(owner.dev_char_dir_);
            break;
        case Kind::bus_dir:
            for (const auto& bus : owner.bus_types_)
            {
                if (status)
                {
                    status = add(bus);
                }
            }
            break;
        case Kind::class_drm_dir:
            for (const auto& link : owner.class_links_)
            {
                if (status)
                {
                    status = add(link);
                }
            }
            break;
        case Kind::dev_char_dir:
            for (const auto& link : owner.char_links_)
            {
                if (status)
                {
                    status = add(link);
                }
            }
            break;
        case Kind::bus_root_dir:
            for (u16 region = 0; region < region_count; ++region)
            {
                if (status && table.sysfs_region(region).used
                    && static_cast<u16>(table.sysfs_region(region).device.bus) == index_)
                {
                    status = add(owner.device_dirs_[region]);
                }
            }
            break;
        case Kind::device_dir:
            for (usize attribute = 0; attribute < device_attribute_count; ++attribute)
            {
                if (status)
                {
                    status = add(owner.device_attrs_[index_ * device_attribute_count + attribute]);
                }
            }
            if (status)
            {
                status = add(owner.device_subsystems_[index_]);
            }
            if (status)
            {
                status = add(owner.drm_dirs_[index_]);
            }
            break;
        case Kind::drm_dir:
            for (u16 node = 0; node < node_count; ++node)
            {
                if (status && table.node(node).used && table.node(node).region == index_)
                {
                    status = add(owner.node_dirs_[node]);
                }
            }
            break;
        case Kind::node_dir:
            for (usize attribute = 0; attribute < node_attribute_count; ++attribute)
            {
                if (status)
                {
                    status = add(owner.node_attrs_[index_ * node_attribute_count + attribute]);
                }
            }
            if (status)
            {
                status = add(owner.node_devices_[index_]);
            }
            if (status)
            {
                status = add(owner.node_subsystems_[index_]);
            }
            break;
        default:
            break;
    }
    if (!status)
    {
        return status;
    }
    return result;
}

Result<PathString> CpuSysFileSystem::DevicePart::directory_path(const Node& root) const
{
    if (!directory())
    {
        return Status::not_directory("sysfs attribute");
    }
    const auto full = path();
    FixedString<128> prefix;
    if (&root == this)
    {
        return PathString{};
    }
    if (&root != &owner_->root_)
    {
        // Another directory of this tree as the root: its own path prefix.
        const auto* base = static_cast<const DevicePart*>(&root);
        bool known = false;
        for (const auto* candidate :
             {&owner_->class_dir_,
              &owner_->class_drm_dir_,
              &owner_->dev_dir_,
              &owner_->dev_char_dir_,
              &owner_->bus_dir_})
        {
            known |= candidate == base;
        }
        if (!known)
        {
            return Status::not_found("directory is outside this root");
        }
        prefix = base->path();
    }
    if (full.view().substr(0, prefix.view().size()) != prefix.view())
    {
        return Status::not_found("directory is outside this root");
    }
    PathString relative;
    if (auto status = relative.assign(full.view().substr(prefix.view().size())); !status)
    {
        return status;
    }
    return relative;
}

Node* CpuSysFileSystem::DevicePart::lookup(std::string_view child)
{
    if (!directory() || !present())
    {
        return nullptr;
    }
    auto& owner = *owner_;
    auto& table = *owner.modules_;
    const auto pick = [&](DevicePart& part) -> Node*
    { return part.present() && part.name() == child ? &part : nullptr; };
    if (child == "..")
    {
        switch (kind_)
        {
            case Kind::class_dir:
            case Kind::dev_dir:
            case Kind::bus_dir:
                return &owner.root_;
            case Kind::class_drm_dir:
                return &owner.class_dir_;
            case Kind::dev_char_dir:
                return &owner.dev_dir_;
            case Kind::bus_type_dir:
                return &owner.bus_dir_;
            case Kind::bus_root_dir:
                return &owner.devices_;
            case Kind::device_dir:
                return &owner.bus_roots_[static_cast<usize>(table.sysfs_region(index_).device.bus) % bus_count];
            case Kind::drm_dir:
                return &owner.device_dirs_[index_];
            case Kind::node_dir:
                return &owner.drm_dirs_[table.node(index_).region % region_count];
            default:
                return nullptr;
        }
    }
    switch (kind_)
    {
        case Kind::class_dir:
            return pick(owner.class_drm_dir_);
        case Kind::dev_dir:
            return pick(owner.dev_char_dir_);
        case Kind::bus_dir:
            for (auto& bus : owner.bus_types_)
            {
                if (auto* found = pick(bus))
                {
                    return found;
                }
            }
            return nullptr;
        case Kind::class_drm_dir:
            for (auto& link : owner.class_links_)
            {
                if (auto* found = pick(link))
                {
                    return found;
                }
            }
            return nullptr;
        case Kind::dev_char_dir:
            for (auto& link : owner.char_links_)
            {
                if (auto* found = pick(link))
                {
                    return found;
                }
            }
            return nullptr;
        case Kind::bus_root_dir:
            for (u16 region = 0; region < region_count; ++region)
            {
                if (table.sysfs_region(region).used
                    && static_cast<u16>(table.sysfs_region(region).device.bus) == index_)
                {
                    if (auto* found = pick(owner.device_dirs_[region]))
                    {
                        return found;
                    }
                }
            }
            return nullptr;
        case Kind::device_dir:
            for (usize attribute = 0; attribute < device_attribute_count; ++attribute)
            {
                if (auto* found = pick(owner.device_attrs_[index_ * device_attribute_count + attribute]))
                {
                    return found;
                }
            }
            if (auto* found = pick(owner.device_subsystems_[index_]))
            {
                return found;
            }
            return pick(owner.drm_dirs_[index_]);
        case Kind::drm_dir:
            for (u16 node = 0; node < node_count; ++node)
            {
                if (table.node(node).used && table.node(node).region == index_)
                {
                    if (auto* found = pick(owner.node_dirs_[node]))
                    {
                        return found;
                    }
                }
            }
            return nullptr;
        case Kind::node_dir:
            for (usize attribute = 0; attribute < node_attribute_count; ++attribute)
            {
                if (auto* found = pick(owner.node_attrs_[index_ * node_attribute_count + attribute]))
                {
                    return found;
                }
            }
            if (auto* found = pick(owner.node_devices_[index_]))
            {
                return found;
            }
            return pick(owner.node_subsystems_[index_]);
        default:
            return nullptr;
    }
}
} // namespace ok::fs
