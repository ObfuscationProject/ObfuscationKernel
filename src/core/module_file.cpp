// Native modules loaded by VFS path: the file is staged in kernel frames,
// loaded from there and the staging frames are released before returning.

#include "ok/core/module_loader.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/smp/kernel_work.hpp"

namespace ok
{
namespace
{
constexpr usize max_native_module_file = 8 * 1024 * 1024;

Result<fs::PathReference> open_module(fs::VirtualFileSystem& vfs, std::string_view path)
{
    auto reference = vfs.resolve(fs::ResolveContext{}, path);
    if (!reference)
    {
        return reference.status();
    }
    if (reference.value().node() == nullptr)
    {
        return Status::not_found("native module path has no node");
    }
    return reference;
}
} // namespace

Result<bool> NativeModuleLoader::file_is_elf(std::string_view path)
{
    if (vfs_ == nullptr)
    {
        return Status::not_initialized("native module loader has no filesystem");
    }
    auto reference = open_module(*vfs_, path);
    if (!reference)
    {
        return reference.status();
    }
    auto head = reference.value().node()->read(0, 4);
    const auto released = reference.value().release();
    if (!head)
    {
        return head.status();
    }
    if (!released)
    {
        return released;
    }
    const auto& bytes = head.value();
    return bytes.size == 4 && bytes.data[0] == std::byte{0x7f} && bytes.data[1] == std::byte{'E'}
           && bytes.data[2] == std::byte{'L'} && bytes.data[3] == std::byte{'F'};
}

Result<NativeModuleContext> NativeModuleLoader::load_file(std::string_view path)
{
    // Under the big kernel lock like every loader entry (docs/modules/locking.md);
    // the VFS gates it takes here (vfs_namespace, fs_provider) rank after it.
    smp::check_bkl("module.load_file");
    if (vfs_ == nullptr || frames_ == nullptr)
    {
        return Status::not_initialized("native module loader has no filesystem or frame allocator");
    }
    auto& frames = *frames_;
    auto reference = open_module(*vfs_, path);
    if (!reference)
    {
        return reference.status();
    }
    auto* node = reference.value().node();
    auto metadata = node->query_metadata();
    if (!metadata)
    {
        static_cast<void>(reference.value().release());
        return metadata.status();
    }
    const usize size = static_cast<usize>(metadata.value().size);
    if (size == 0 || size > max_native_module_file)
    {
        static_cast<void>(reference.value().release());
        return Status::invalid_argument("native module file is empty or above the loader bound");
    }
    memory::ChargeAccount staging_charges;
    const usize pages = (size + frames.page_size() - 1) / frames.page_size();
    auto staging = frames.allocate_contiguous(pages, staging_charges);
    if (!staging)
    {
        static_cast<void>(reference.value().release());
        return staging.status();
    }
    auto* bytes = reinterpret_cast<std::byte*>(staging.value().address);
    Status read_status{};
    for (usize offset = 0; offset < size;)
    {
        auto chunk = node->read(offset, size - offset);
        if (!chunk)
        {
            read_status = chunk.status();
            break;
        }
        if (chunk.value().size == 0 || chunk.value().size > size - offset)
        {
            read_status = Status::io_error("native module file read was short");
            break;
        }
        for (usize i = 0; i < chunk.value().size; ++i)
        {
            bytes[offset + i] = chunk.value().data[i];
        }
        offset += chunk.value().size;
    }
    const auto released = reference.value().release();
    Result<NativeModuleContext> loaded = read_status
                                             ? (released ? load({bytes, size}) : Result<NativeModuleContext>(released))
                                             : Result<NativeModuleContext>(read_status);
    static_cast<void>(frames.release_contiguous(staging.value(), pages, staging_charges));
    return loaded;
}

} // namespace ok
