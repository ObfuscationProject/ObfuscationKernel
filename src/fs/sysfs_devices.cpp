// The device part of sysfs (docs/modules/module-files.md, GPU plan K2 row
// 16): what libdrm's drmGetDevice2 and Mesa's loader read to find a DRM
// device from its node, served from the module file table.
#include "ok/fs/sysfs.hpp"

namespace ok::fs
{
namespace
{
using Kind = CpuSysFileSystem::PartKind;
constexpr std::array<std::string_view, CpuSysFileSystem::bus_count> bus_names{"pci", "virtio", "platform"};
constexpr std::array<std::string_view, CpuSysFileSystem::bus_count> bus_roots{"pci0000:00", "virtio", "platform"};
constexpr std::array<std::string_view, CpuSysFileSystem::device_attribute_count> device_attribute_names{
    "vendor", "device", "subsystem_vendor", "subsystem_device", "revision", "class", "uevent"};
constexpr std::array<std::string_view, CpuSysFileSystem::node_attribute_count> node_attribute_names{"dev", "uevent"};
constexpr usize attribute_size = 4096;
constexpr u64 part_inode_base = 0x1000;

void kernel_attributes(FileAttributes &attributes, u64 inode)
{
    attributes.inode = inode;
    attributes.mark(Attribute::inode);
    attributes.mark(Attribute::blocks512);
    for (auto *time : {&attributes.access, &attributes.modification, &attributes.change})
        *time = {.seconds = 0, .nanoseconds = 0, .source = TimestampSource::kernel_fixed};
    attributes.mark(Attribute::access_time);
    attributes.mark(Attribute::modification_time);
    attributes.mark(Attribute::change_time);
}

template <usize N> void hex(FixedString<N> &text, u32 value, usize digits, bool upper = false)
{
    const char *table = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (usize digit = digits; digit-- > 0;) static_cast<void>(text.append(table[(value >> (4 * digit)) & 0xf]));
}
template <usize N> void decimal(FixedString<N> &text, u32 value)
{
    char digits[10];
    usize count = 0;
    do digits[count++] = static_cast<char>('0' + value % 10);
    while ((value /= 10) != 0);
    while (count) static_cast<void>(text.append(digits[--count]));
}
template <usize N> void put(FixedString<N> &text, std::string_view value)
{
    static_cast<void>(text.append(value));
}
} // namespace

bool CpuSysFileSystem::DevicePart::present() const
{
    if (!owner_) return false;
    auto &table = *owner_->modules_;
    switch (kind_)
    {
    case Kind::class_dir: case Kind::class_drm_dir: case Kind::dev_dir: case Kind::dev_char_dir: case Kind::bus_dir:
        // Present once a module described a device (the CPU part alone
        // stays as it was).
        for (u16 region = 0; region < region_count; ++region)
            if (table.sysfs_region(region).used) return true;
        return false;
    case Kind::bus_type_dir:
    case Kind::bus_root_dir:
        for (u16 region = 0; region < region_count; ++region)
        {
            const auto view = table.sysfs_region(region);
            if (view.used && static_cast<u16>(view.device.bus) == index_) return true;
        }
        return false;
    case Kind::device_dir: case Kind::device_subsystem: case Kind::drm_dir:
        return table.sysfs_region(index_).used;
    case Kind::device_attr:
    {
        const auto view = table.sysfs_region(index_ / 8);
        // The PCI identity is a PCI (or virtio) device's; uevent is every bus's.
        return view.used && (index_ % 8 == 6 || view.device.bus != ModuleBus::platform);
    }
    case Kind::node_dir: case Kind::node_device: case Kind::node_subsystem: case Kind::class_link: case Kind::char_link:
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
    case Kind::device_attr: case Kind::node_attr: case Kind::device_subsystem: case Kind::node_device:
    case Kind::node_subsystem: case Kind::class_link: case Kind::char_link:
        return false;
    default:
        return true;
    }
}

std::string_view CpuSysFileSystem::DevicePart::name() const
{
    if (!owner_) return {};
    auto &table = *owner_->modules_;
    switch (kind_)
    {
    case Kind::class_dir: return "class";
    case Kind::class_drm_dir: return "drm";
    case Kind::dev_dir: return "dev";
    case Kind::dev_char_dir: return "char";
    case Kind::bus_dir: return "bus";
    case Kind::bus_type_dir: return bus_names[index_ % bus_count];
    case Kind::bus_root_dir: return bus_roots[index_ % bus_count];
    case Kind::device_dir: return table.sysfs_region(index_).device.name;
    case Kind::device_attr: return device_attribute_names[index_ % 8 % device_attribute_count];
    case Kind::device_subsystem: case Kind::node_subsystem: return "subsystem";
    case Kind::drm_dir: return "drm";
    case Kind::node_dir: case Kind::class_link: return table.node_name(index_);
    case Kind::node_attr: return node_attribute_names[index_ % 2];
    case Kind::node_device: return "device";
    case Kind::char_link: return table.node_number(index_);
    }
    return {};
}

FixedString<128> CpuSysFileSystem::DevicePart::path() const
{
    FixedString<128> text;
    if (!owner_) return text;
    auto &table = *owner_->modules_;
    const auto device_path = [&](u16 region) {
        const auto view = table.sysfs_region(region);
        put(text, "/devices/");
        put(text, bus_roots[static_cast<usize>(view.device.bus) % bus_count]);
        put(text, "/");
        put(text, view.device.name);
    };
    switch (kind_)
    {
    case Kind::class_dir: put(text, "/class"); break;
    case Kind::class_drm_dir: put(text, "/class/drm"); break;
    case Kind::dev_dir: put(text, "/dev"); break;
    case Kind::dev_char_dir: put(text, "/dev/char"); break;
    case Kind::bus_dir: put(text, "/bus"); break;
    case Kind::bus_type_dir: put(text, "/bus/"); put(text, bus_names[index_ % bus_count]); break;
    case Kind::bus_root_dir: put(text, "/devices/"); put(text, bus_roots[index_ % bus_count]); break;
    case Kind::device_dir: device_path(index_); break;
    case Kind::device_attr: device_path(index_ / 8); put(text, "/"); put(text, name()); break;
    case Kind::device_subsystem: device_path(index_); put(text, "/subsystem"); break;
    case Kind::drm_dir: device_path(index_); put(text, "/drm"); break;
    case Kind::node_dir: case Kind::node_device: case Kind::node_subsystem: case Kind::node_attr:
    {
        const u16 node = kind_ == Kind::node_attr ? index_ / 2 : index_;
        device_path(table.node(node).region);
        put(text, "/drm/");
        put(text, table.node_name(node));
        if (kind_ != Kind::node_dir) { put(text, "/"); put(text, name()); }
        break;
    }
    case Kind::class_link: put(text, "/class/drm/"); put(text, name()); break;
    case Kind::char_link: put(text, "/dev/char/"); put(text, name()); break;
    }
    return text;
}

// An attribute's content or a symlink's target.
FixedString<128> CpuSysFileSystem::DevicePart::text() const
{
    FixedString<128> text;
    if (!owner_ || !present()) return text;
    auto &table = *owner_->modules_;
    switch (kind_)
    {
    case Kind::device_attr:
    {
        const auto view = table.sysfs_region(index_ / 8);
        const auto &device = view.device;
        switch (index_ % 8)
        {
        case 0: put(text, "0x"); hex(text, device.vendor, 4); break;
        case 1: put(text, "0x"); hex(text, device.device, 4); break;
        case 2: put(text, "0x"); hex(text, device.subsystem_vendor, 4); break;
        case 3: put(text, "0x"); hex(text, device.subsystem_device, 4); break;
        case 4: put(text, "0x"); hex(text, device.revision, 2); break;
        case 5: put(text, "0x"); hex(text, device.class_code, 6); break;
        default:
            put(text, "DRIVER="); put(text, device.driver); put(text, "\n");
            if (device.bus == ModuleBus::platform)
            {
                put(text, "MODALIAS=platform:"); put(text, device.name);
                break;
            }
            put(text, "PCI_CLASS="); hex(text, device.class_code, device.class_code > 0xfffff ? 6 : 5, true);
            put(text, "\nPCI_ID="); hex(text, device.vendor, 4, true); put(text, ":"); hex(text, device.device, 4, true);
            put(text, "\nPCI_SUBSYS_ID="); hex(text, device.subsystem_vendor, 4, true); put(text, ":");
            hex(text, device.subsystem_device, 4, true);
            if (device.bus == ModuleBus::pci) { put(text, "\nPCI_SLOT_NAME="); put(text, device.name); }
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
            decimal(text, node.major); put(text, ":"); decimal(text, node.minor); put(text, "\n");
            break;
        }
        put(text, "MAJOR="); decimal(text, node.major);
        put(text, "\nMINOR="); decimal(text, node.minor);
        put(text, "\nDEVNAME=");
        if (node.directory >= 0) { put(text, table.directory_name(static_cast<u16>(node.directory))); put(text, "/"); }
        put(text, node.name.view());
        put(text, "\nDEVTYPE=drm_minor\n");
        break;
    }
    case Kind::device_subsystem:
        put(text, "../../../bus/"); put(text, bus_names[static_cast<usize>(table.sysfs_region(index_).device.bus) % bus_count]);
        break;
    case Kind::node_device: put(text, "../../../"); put(text, table.sysfs_region(table.node(index_).region).device.name); break;
    case Kind::node_subsystem: put(text, "../../../../../class/drm"); break;
    case Kind::class_link:
    case Kind::char_link:
    {
        const auto view = table.sysfs_region(table.node(index_).region);
        put(text, "../../devices/"); put(text, bus_roots[static_cast<usize>(view.device.bus) % bus_count]);
        put(text, "/"); put(text, view.device.name); put(text, "/drm/"); put(text, table.node_name(index_));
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
        Metadata result{.type = NodeType::directory, .size = 0, .mode = mode_for(NodeType::directory, 0755u),
                        .uid = 0, .gid = 0, .link_count = 2, .block_size = metadata_block_size, .blocks = 0};
        kernel_attributes(result.attributes, inode);
        return result;
    }
    const bool link = kind_ != Kind::device_attr && kind_ != Kind::node_attr;
    Metadata result{.type = link ? NodeType::symlink : NodeType::regular,
                    .size = link ? text().view().size() : attribute_size,
                    .mode = link ? mode_for(NodeType::symlink, 0777u) : mode_for(NodeType::regular, 0444u),
                    .uid = 0, .gid = 0, .link_count = 1, .block_size = metadata_block_size, .blocks = 0};
    kernel_attributes(result.attributes, inode);
    return result;
}

Result<FileBuffer> CpuSysFileSystem::DevicePart::read(usize offset, usize count) const
{
    if (directory()) return Status::is_directory("sysfs directory");
    if (!present()) return Status::not_found("sysfs device node was withdrawn");
    const auto content = text();
    FileBuffer bytes{};
    for (usize i = offset; i < content.view().size() && bytes.size < count && bytes.size < bytes.data.size(); ++i)
        bytes.data[bytes.size++] = static_cast<std::byte>(content.view()[i]);
    return bytes;
}

ControlNode CpuSysFileSystem::DevicePart::control_node() const
{
    return kind_ == Kind::device_attr || kind_ == Kind::node_attr ? ControlNode{.kind = ControlNodeKind::attribute}
                                                                  : ControlNode{};
}

Result<DirectoryListing> CpuSysFileSystem::DevicePart::list(DirectoryReadIntent) const
{
    if (!directory()) return Status::not_directory("sysfs attribute");
    Result<DirectoryListing> result{std::in_place};
    auto &listing = result.value();
    auto add = [&](const Node &node) -> Status {
        if (listing.count == listing.entries.size()) return Status::success();
        const auto *part = static_cast<const DevicePart *>(&node);
        if (!part->present()) return Status::success();
        auto &entry = listing.entries[listing.count++];
        entry.metadata = node.metadata();
        return entry.name.assign(node.name());
    };
    auto &owner = *owner_;
    auto &table = *owner.modules_;
    Status status{};
    switch (kind_)
    {
    case Kind::class_dir: status = add(owner.class_drm_dir_); break;
    case Kind::dev_dir: status = add(owner.dev_char_dir_); break;
    case Kind::bus_dir:
        for (const auto &bus : owner.bus_types_) if (status) status = add(bus);
        break;
    case Kind::class_drm_dir:
        for (const auto &link : owner.class_links_) if (status) status = add(link);
        break;
    case Kind::dev_char_dir:
        for (const auto &link : owner.char_links_) if (status) status = add(link);
        break;
    case Kind::bus_root_dir:
        for (u16 region = 0; region < region_count; ++region)
            if (status && table.sysfs_region(region).used && static_cast<u16>(table.sysfs_region(region).device.bus) == index_)
                status = add(owner.device_dirs_[region]);
        break;
    case Kind::device_dir:
        for (usize attribute = 0; attribute < device_attribute_count; ++attribute)
            if (status) status = add(owner.device_attrs_[index_ * device_attribute_count + attribute]);
        if (status) status = add(owner.device_subsystems_[index_]);
        if (status) status = add(owner.drm_dirs_[index_]);
        break;
    case Kind::drm_dir:
        for (u16 node = 0; node < node_count; ++node)
            if (status && table.node(node).used && table.node(node).region == index_) status = add(owner.node_dirs_[node]);
        break;
    case Kind::node_dir:
        for (usize attribute = 0; attribute < node_attribute_count; ++attribute)
            if (status) status = add(owner.node_attrs_[index_ * node_attribute_count + attribute]);
        if (status) status = add(owner.node_devices_[index_]);
        if (status) status = add(owner.node_subsystems_[index_]);
        break;
    default:
        break;
    }
    if (!status) return status;
    return result;
}

Result<FixedString<96>> CpuSysFileSystem::DevicePart::directory_path(const Node &root) const
{
    if (!directory()) return Status::not_directory("sysfs attribute");
    const auto full = path();
    FixedString<128> prefix;
    if (&root == this) return FixedString<96>{};
    if (&root != &owner_->root_)
    {
        // Another directory of this tree as the root: its own path prefix.
        const auto *base = static_cast<const DevicePart *>(&root);
        bool known = false;
        for (const auto *candidate : {&owner_->class_dir_, &owner_->class_drm_dir_, &owner_->dev_dir_,
                                      &owner_->dev_char_dir_, &owner_->bus_dir_})
            known |= candidate == base;
        if (!known) return Status::not_found("directory is outside this root");
        prefix = base->path();
    }
    if (full.view().substr(0, prefix.view().size()) != prefix.view()) return Status::not_found("directory is outside this root");
    FixedString<96> relative;
    if (auto status = relative.assign(full.view().substr(prefix.view().size())); !status) return status;
    return relative;
}

Node *CpuSysFileSystem::DevicePart::lookup(std::string_view child)
{
    if (!directory() || !present()) return nullptr;
    auto &owner = *owner_;
    auto &table = *owner.modules_;
    const auto pick = [&](DevicePart &part) -> Node * { return part.present() && part.name() == child ? &part : nullptr; };
    if (child == "..")
    {
        switch (kind_)
        {
        case Kind::class_dir: case Kind::dev_dir: case Kind::bus_dir: return &owner.root_;
        case Kind::class_drm_dir: return &owner.class_dir_;
        case Kind::dev_char_dir: return &owner.dev_dir_;
        case Kind::bus_type_dir: return &owner.bus_dir_;
        case Kind::bus_root_dir: return &owner.devices_;
        case Kind::device_dir: return &owner.bus_roots_[static_cast<usize>(table.sysfs_region(index_).device.bus) % bus_count];
        case Kind::drm_dir: return &owner.device_dirs_[index_];
        case Kind::node_dir: return &owner.drm_dirs_[table.node(index_).region % region_count];
        default: return nullptr;
        }
    }
    switch (kind_)
    {
    case Kind::class_dir: return pick(owner.class_drm_dir_);
    case Kind::dev_dir: return pick(owner.dev_char_dir_);
    case Kind::bus_dir:
        for (auto &bus : owner.bus_types_) if (auto *found = pick(bus)) return found;
        return nullptr;
    case Kind::class_drm_dir:
        for (auto &link : owner.class_links_) if (auto *found = pick(link)) return found;
        return nullptr;
    case Kind::dev_char_dir:
        for (auto &link : owner.char_links_) if (auto *found = pick(link)) return found;
        return nullptr;
    case Kind::bus_root_dir:
        for (u16 region = 0; region < region_count; ++region)
            if (table.sysfs_region(region).used && static_cast<u16>(table.sysfs_region(region).device.bus) == index_)
                if (auto *found = pick(owner.device_dirs_[region])) return found;
        return nullptr;
    case Kind::device_dir:
        for (usize attribute = 0; attribute < device_attribute_count; ++attribute)
            if (auto *found = pick(owner.device_attrs_[index_ * device_attribute_count + attribute])) return found;
        if (auto *found = pick(owner.device_subsystems_[index_])) return found;
        return pick(owner.drm_dirs_[index_]);
    case Kind::drm_dir:
        for (u16 node = 0; node < node_count; ++node)
            if (table.node(node).used && table.node(node).region == index_)
                if (auto *found = pick(owner.node_dirs_[node])) return found;
        return nullptr;
    case Kind::node_dir:
        for (usize attribute = 0; attribute < node_attribute_count; ++attribute)
            if (auto *found = pick(owner.node_attrs_[index_ * node_attribute_count + attribute])) return found;
        if (auto *found = pick(owner.node_devices_[index_])) return found;
        return pick(owner.node_subsystems_[index_]);
    default:
        return nullptr;
    }
}
} // namespace ok::fs
