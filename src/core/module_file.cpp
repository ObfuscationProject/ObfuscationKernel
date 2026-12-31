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

Result<u32> NativeModuleLoader::file_magic(std::string_view path)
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
    u32 magic = 0;
    if (head.value().size == 4)
    {
        for (usize i = 0; i < 4; ++i)
        {
            magic |= std::to_integer<u32>(head.value().data[i]) << (8 * i);
        }
    }
    return magic;
}

Result<bool> NativeModuleLoader::file_is_elf(std::string_view path)
{
    auto magic = file_magic(path);
    return magic ? Result<bool>(magic.value() == 0x464c457f) : Result<bool>(magic.status());
}

Result<NativeModuleLoader::StagedFile> NativeModuleLoader::stage_file(
    std::string_view path,
    memory::ChargeAccount& charges
)
{
    // Under the big kernel lock like every loader entry (docs/modules/locking.md);
    // the VFS gates it takes here (vfs_namespace, fs_provider) rank after it.
    smp::check_bkl("module.stage_file");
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
    const usize pages = (size + frames.page_size() - 1) / frames.page_size();
    auto staging = frames.allocate_contiguous(pages, charges);
    if (!staging)
    {
        static_cast<void>(reference.value().release());
        return staging.status();
    }
    auto* bytes = reinterpret_cast<std::byte*>(staging.value().address);
    const StagedFile file{staging.value(), pages, {bytes, size}};
    Status status{};
    for (usize offset = 0; offset < size;)
    {
        auto chunk = node->read(offset, size - offset);
        if (!chunk)
        {
            status = chunk.status();
            break;
        }
        if (chunk.value().size == 0 || chunk.value().size > size - offset)
        {
            status = Status::io_error("native module file read was short");
            break;
        }
        for (usize i = 0; i < chunk.value().size; ++i)
        {
            bytes[offset + i] = chunk.value().data[i];
        }
        offset += chunk.value().size;
    }
    if (auto released = reference.value().release(); status)
    {
        status = released;
    }
    if (!status)
    {
        static_cast<void>(release_staged(file, charges));
        return status;
    }
    return file;
}

Status NativeModuleLoader::release_staged(const StagedFile& file, memory::ChargeAccount& charges)
{
    return frames_->release_contiguous(file.first, file.pages, charges);
}

Result<NativeModuleContext> NativeModuleLoader::load_file(std::string_view path)
{
    memory::ChargeAccount charges;
    auto file = stage_file(path, charges);
    if (!file)
    {
        return file.status();
    }
    auto loaded = load(file.value().bytes);
    static_cast<void>(release_staged(file.value(), charges));
    return loaded;
}

} // namespace ok
