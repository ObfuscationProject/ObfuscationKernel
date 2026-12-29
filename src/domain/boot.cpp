#include "boot.hpp"

#include "service.hpp"

namespace ok::domain
{
#if defined(OK_ARCH_TARGET_X86_64)
namespace x86
{
void probe(Writer write);
} // namespace x86
#endif

void boot(Writer write)
{
#if defined(OK_ARCH_TARGET_X86_64)
    x86::probe(write);
#else
    write("OK_LIBLINUX refused=unsupported-architecture\n");
#endif
}
} // namespace ok::domain
