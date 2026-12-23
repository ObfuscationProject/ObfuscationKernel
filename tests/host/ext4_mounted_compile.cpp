#include <ok/core/module.hpp>
#include <ok/fs/ext4/mount.hpp>
static_assert(ok::kernel_module_abi_version == 102);
template class ok::fs::Ext4MountedMetadata<4>;
