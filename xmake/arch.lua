OK_SUPPORTED_ARCHES = {
    "i386", "x86_64", "aarch64", "arm32", "rv64", "rv32", "loongarch64",
    "mips", "mips64", "ppc"
}

OK_BOOTABLE_QEMU_CAPABILITIES = {
    "serial_console", "framebuffer", "keyboard_input", "mouse_input", "pci_bus",
    "virtio_block", "virtio_gpu", "ramfb", "usb_hid", "network_loopback"
}

OK_SERIAL_WINDOW_QEMU_CAPABILITIES = {
    "serial_console", "framebuffer", "keyboard_input", "mouse_input", "pci_bus",
    "virtio_block", "virtio_gpu", "usb_hid", "network_loopback"
}

OK_PROFILE_CAPABILITIES = {
    "serial_console", "network_loopback"
}

-- Native module objects (ELF ET_REL, ok/core/module_abi.hpp) compile with the
-- SDK cxxflags plus these. No common symbols, no unwind tables and, where the
-- assembler would otherwise emit linker-relaxation sequences, no relaxation:
-- the loader applies relocations exactly and never relaxes. MIPS stays
-- non-PIC (no GOT/abicalls), PowerPC keeps small data off (-msdata=none).
-- OK_NATIVE_MODULE_BUILD makes header-inline kernel state extern, imported
-- from the kernel (ok/core/kernel_state.hpp).
OK_MODULE_CXXFLAGS = {"-fno-pic", "-fno-pie", "-fno-common", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
                      "-DOK_NATIVE_MODULE_BUILD"}

OK_ARCH_SPECS = {
    i386 = {
        define = "OK_ARCH_TARGET_I386",
        source = "i386",
        triple = "i386-elf",
        boot_source = "src/arch/i386/boot.S",
        linker_script = "src/arch/i386/linker.ld",
        qemu_system = "qemu-system-i386",
        platform_source = "src/arch/x86_common/platform.cpp",
        freestanding_cxxflags = {"-mno-sse", "-mno-sse2"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    x86_64 = {
        define = "OK_ARCH_TARGET_X86_64",
        source = "x86_64",
        triple = "x86_64-elf",
        boot_source = "src/arch/x86_64/boot.S",
        linker_script = "src/arch/x86_64/linker.ld",
        qemu_system = "qemu-system-x86_64",
        platform_source = "src/arch/x86_common/platform.cpp",
        freestanding_cxxflags = {"-mno-red-zone", "-mcmodel=kernel"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    aarch64 = {
        define = "OK_ARCH_TARGET_AARCH64",
        source = "aarch64",
        triple = "aarch64-elf",
        boot_source = "src/arch/aarch64/boot.S",
        linker_script = "src/arch/aarch64/linker.ld",
        qemu_system = "qemu-system-aarch64",
        platform_source = "src/arch/aarch64/platform.cpp",
        image_format = "linux-image",
        -- Kernel code runs with the MMU off, where every data access is Device
        -- memory and an unaligned access faults (QEMU 9+ enforces this too).
        freestanding_cxxflags = {"-mno-outline-atomics", "-mgeneral-regs-only", "-mstrict-align"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    arm32 = {
        define = "OK_ARCH_TARGET_ARM32",
        source = "arm32",
        triple = "arm-none-eabi",
        boot_source = "src/arch/arm32/boot.S",
        linker_script = "src/arch/arm32/linker.ld",
        qemu_system = "qemu-system-arm",
        platform_source = "src/arch/arm32/platform.cpp",
        image_format = "arm32-linux-image",
        -- Kernel code runs with the MMU off (Device memory), where unaligned
        -- accesses fault; stop GCC from merging or splitting into them.
        freestanding_cxxflags = {"-march=armv7-a", "-marm", "-mno-unaligned-access"},
        freestanding_asflags = {"-march=armv7-a", "-marm"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    rv64 = {
        define = "OK_ARCH_TARGET_RV64",
        source = "rv64",
        triple = "riscv64-elf",
        boot_source = "src/arch/rv64/boot.S",
        linker_script = "src/arch/rv64/linker.ld",
        qemu_system = "qemu-system-riscv64",
        platform_source = "src/arch/rv64/platform.cpp",
        image_format = "elf",
        freestanding_cxxflags = {"-mcmodel=medany"},
        freestanding_asflags = {"-mcmodel=medany"},
        module_cxxflags = {"-mno-relax"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    rv32 = {
        define = "OK_ARCH_TARGET_RV32",
        source = "rv32",
        triple = "riscv32-elf",
        boot_source = "src/arch/rv32/boot.S",
        linker_script = "src/arch/rv32/linker.ld",
        qemu_system = "qemu-system-riscv32",
        platform_source = "src/arch/rv32/platform.cpp",
        image_format = "elf",
        freestanding_cxxflags = {"-mcmodel=medany"},
        freestanding_asflags = {"-mcmodel=medany"},
        module_cxxflags = {"-mno-relax"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    loongarch64 = {
        define = "OK_ARCH_TARGET_LOONGARCH64",
        source = "loongarch64",
        triple = "loongarch64-elf",
        boot_source = "src/arch/loongarch64/boot.S",
        linker_script = "src/arch/loongarch64/linker.ld",
        qemu_system = "qemu-system-loongarch64",
        platform_source = "src/arch/loongarch64/platform.cpp",
        image_format = "elf",
        freestanding_cxxflags = {"-msimd=none"},
        freestanding_asflags = {"-msimd=none"},
        freestanding_ldflags = {"-msimd=none"},
        module_cxxflags = {"-mno-relax"},
        capabilities = OK_BOOTABLE_QEMU_CAPABILITIES
    },
    mips = {
        define = "OK_ARCH_TARGET_MIPS",
        source = "mips",
        triple = "mips-elf",
        boot_source = "src/arch/mips/boot.S",
        linker_script = "src/arch/mips/linker.ld",
        qemu_system = "qemu-system-mips",
        platform_source = "src/arch/mips/platform.cpp",
        image_format = "elf",
        freestanding_cxxflags = {"-march=mips32r2", "-G0"},
        freestanding_asflags = {"-march=mips32r2", "-G0"},
        freestanding_ldflags = {"-march=mips32r2", "-G0"},
        module_cxxflags = {"-mno-abicalls"},
        capabilities = OK_SERIAL_WINDOW_QEMU_CAPABILITIES
    },
    mips64 = {
        define = "OK_ARCH_TARGET_MIPS64",
        source = "mips64",
        triple = "mips64-elf",
        boot_source = "src/arch/mips64/boot.S",
        linker_script = "src/arch/mips64/linker.ld",
        qemu_system = "qemu-system-mips64",
        platform_source = "src/arch/mips64/platform.cpp",
        image_format = "elf",
        freestanding_cxxflags = {"-march=mips64r2", "-mabi=64", "-G0"},
        freestanding_asflags = {"-march=mips64r2", "-mabi=64", "-G0"},
        freestanding_ldflags = {"-march=mips64r2", "-mabi=64", "-G0"},
        -- `ld -r` defaults to the o32 emulation on this toolchain.
        module_ldflags = {"--oformat=elf64-bigmips"},
        module_cxxflags = {"-mno-abicalls"},
        capabilities = OK_SERIAL_WINDOW_QEMU_CAPABILITIES
    },
    ppc = {
        define = "OK_ARCH_TARGET_PPC",
        source = "ppc",
        triple = "powerpc-eabi",
        boot_source = "src/arch/ppc/boot.S",
        linker_script = "src/arch/ppc/linker.ld",
        qemu_system = "qemu-system-ppc",
        platform_source = "src/arch/ppc/platform.cpp",
        freestanding_cxxflags = {"-msoft-float", "-msdata=none"},
        freestanding_asflags = {"-msoft-float", "-msdata=none"},
        freestanding_ldflags = {"-msoft-float", "-msdata=none"},
        image_format = "elf",
        capabilities = OK_SERIAL_WINDOW_QEMU_CAPABILITIES
    },
}

function ok_normalize_arch(arch)
    if arch == nil or arch == "" then
        return "x86_64"
    end
    if arch == "x64" then
        return "x86_64"
    end
    if arch == "arm64" then
        return "aarch64"
    end
    if arch == "arm" then
        return "arm32"
    end
    if arch == "riscv64" then
        return "rv64"
    end
    if arch == "riscv32" then
        return "rv32"
    end
    if arch == "loong64" then
        return "loongarch64"
    end
    if arch == "powerpc" then
        return "ppc"
    end
    return arch
end

function ok_current_arch()
    return ok_normalize_arch(get_config("arch"))
end

function ok_arch_spec(arch)
    return OK_ARCH_SPECS[ok_normalize_arch(arch)]
end

function ok_arch_capabilities(arch)
    local spec = ok_arch_spec(arch)
    return spec and spec.capabilities or {}
end

function ok_require_arch(arch)
    local normalized = ok_normalize_arch(arch)
    local spec = OK_ARCH_SPECS[normalized]
    return normalized, spec
end

function ok_smp_enabled(spec)
    if spec.source == "i386" or spec.source == "rv32" or spec.source == "arm32" then
        if not get_config("smp32") and (tonumber(get_config("qemu_smp")) or 1) <= 1 then
            return false
        end
    end
    return os.isfile(path.join(os.projectdir(), "src/arch", spec.source, "smp.cpp"))
end

function add_ok_arch_profile()
    local _, spec = ok_require_arch(ok_current_arch())
    add_defines(spec.define)
    -- Every kernel unit and every unit built with the SDK sees it: the type of
    -- a FineLock, and with it the layout of exported objects, depends on it.
    if ok_smp_enabled(spec) then
        add_defines("OK_ARCH_SMP_START")
        if spec.source == "i386" then
            -- CMPXCHG and CMPXCHG8B for futex words and aligned PAE entries.
            add_cxxflags("-march=i686", {force = true})
        end
    end
end

function add_ok_arch_files()
    local _, spec = ok_require_arch(ok_current_arch())
    add_files(path.join(os.projectdir(), "src/arch/arch.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/code_publication.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/kernel_mappings.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/task_switch.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/clock.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/user_clock_code.cpp"),
              {cxxflags = {"-fno-pic", "-fno-pie", "-fno-stack-protector", "-fno-tree-vectorize"}})
    add_files(path.join(os.projectdir(), "src/arch/pci_config.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/realtime.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/terminal_power.cpp"))
    add_files(path.join(os.projectdir(), "src/arch/platform_power.cpp"))
    add_files(path.join(os.projectdir(), "src/arch", spec.source, "ops.cpp"))
    if os.isfile(path.join(os.projectdir(), "src/arch", spec.source, "execution.cpp")) then
        add_files(path.join(os.projectdir(), "src/arch", spec.source, "execution.cpp"))
        add_files(path.join(os.projectdir(), "src/arch", spec.source, "execution.S"))
    else
        add_files(path.join(os.projectdir(), "src/arch", "execution_stub.cpp"))
    end
    -- Profiles that start secondary CPUs link their own smp.cpp (and smp.S).
    -- OK_ARCH_SMP_START (add_ok_arch_profile) lets code that relies on a UP
    -- profile refuse to build.
    if ok_smp_enabled(spec) then
        add_files(path.join(os.projectdir(), "src/arch", spec.source, "smp.cpp"))
        if os.isfile(path.join(os.projectdir(), "src/arch", spec.source, "smp.S")) then
            add_files(path.join(os.projectdir(), "src/arch", spec.source, "smp.S"))
        end
    else
        add_files(path.join(os.projectdir(), "src/arch", "smp_stub.cpp"))
    end
end

function add_ok_boot_files()
    local arch, spec = ok_require_arch(ok_current_arch())
    if spec.boot_source == nil or spec.linker_script == nil then
        before_build(function ()
            raise("bootable kernel output is not implemented for %s yet", arch)
        end)
        return
    end
    add_files(spec.boot_source)
    if spec.platform_source then
        add_files(spec.platform_source)
    end
    set_values("ok.linker_script", path.join(os.projectdir(), spec.linker_script))
    set_values("ok.image_format", spec.image_format or "bios-disk")
    set_values("ok.kernel_bin", path.join(os.projectdir(), "build", "linux", arch, get_config("mode") or "release", "kernel.bin"))
end

function add_ok_freestanding_toolchain()
    local arch, spec = ok_require_arch(ok_current_arch())
    if spec == nil then
        raise("unsupported kernel arch '%s'; use one of: %s", arch, table.concat(OK_SUPPORTED_ARCHES, ", "))
    end
    set_values("ok.triple", spec.triple)
    if get_config("systoolchain_dir") then
        set_toolchains("ok-local-cross")
    else
        set_toolchains("cross@systoolchain")
        add_packages("systoolchain")
    end
end

function add_ok_freestanding_arch_flags()
    local arch, spec = ok_require_arch(ok_current_arch())
    -- The middle of an owned identity turn can keep the user's FP bank live.
    if arch == "x86_64" or arch == "i386" or arch == "aarch64" then
        if arch ~= "aarch64" then
            add_cxxflags("-mgeneral-regs-only", {force = true})
        end
        add_defines("OK_GPR_ENTRY")
    end
    if spec.freestanding_cxxflags then
        for _, flag in ipairs(spec.freestanding_cxxflags) do
            add_cxxflags(flag, {force = true})
        end
    end
    if spec.freestanding_asflags then
        for _, flag in ipairs(spec.freestanding_asflags) do
            add_asflags(flag, {force = true})
        end
    end
    if spec.freestanding_ldflags then
        for _, flag in ipairs(spec.freestanding_ldflags) do
            add_ldflags(flag, {force = true})
        end
    end
end

-- `ld -r` flags that merge a module's objects into one relocatable object.
function ok_module_ldflags(arch)
    local spec = ok_arch_spec(arch)
    return spec and spec.module_ldflags or {}
end

-- The module flags for one profile: the shared set, then the profile's own.
function ok_module_cxxflags(arch)
    local flags = {}
    for _, flag in ipairs(OK_MODULE_CXXFLAGS) do table.insert(flags, flag) end
    local spec = ok_arch_spec(arch)
    for _, flag in ipairs(spec and spec.module_cxxflags or {}) do table.insert(flags, flag) end
    return flags
end

function add_ok_debug_test_points()
    if is_mode("debug") then
        add_defines("OK_ENABLE_TEST_POINTS")
    end
end

-- Ranked spin lock order, owner and LIFO checks (ok/smp/lock.hpp).
function add_ok_debug_lock_checks()
    if is_mode("debug") then
        add_defines("OK_LOCK_DEBUG")
    end
end

-- The native step and the unlocked syscall rows run without the big kernel
-- lock on every profile (src/user/runtime/dispatch_policy.hpp); option
-- smp_unlocked=n is the A/B arm. The private futex peer fixture keeps every
-- syscall under the kernel lock. OK_BKL_DISPATCH_FORCED marks those two
-- builds on every profile: they run the step and dispatch every syscall
-- under the kernel lock whatever the tables say.
function add_ok_smp_unlocked()
    if not has_config("smp_unlocked") or
            (get_config("private_futex_peer_fixture") and is_mode("debug")) then
        add_defines("OK_BKL_DISPATCH_FORCED")
    end
end

function add_ok_kernel_gui_option()
    add_options("kernel_gui")
    if has_config("kernel_gui") then
        add_defines("OK_ENABLE_KERNEL_GUI")
    end
end

-- Explicit local SDK override; the default continues to use the package.
if get_config("systoolchain_dir") then
    toolchain("ok-local-cross")
        set_kind("standalone")
        local _, spec = ok_require_arch(ok_current_arch())
        local bindir = path.join(path.absolute(get_config("systoolchain_dir"), os.projectdir()), "bin")
        set_bindir(bindir)
        on_check(function (toolchain)
            for _, tool in ipairs({"gcc", "g++", "ar", "objcopy"}) do
                assert(os.isfile(path.join(bindir, spec.triple .. "-" .. tool)),
                    "local SysToolchain is missing %s-%s in %s", spec.triple, tool, bindir)
            end
            assert(os.iorunv(path.join(bindir, spec.triple .. "-gcc"), {"-dumpmachine"}):trim() == spec.triple,
                "local SysToolchain compiler target mismatch")
            return true
        end)
        set_toolset("cc", path.join(bindir, spec.triple .. "-gcc"))
        set_toolset("cxx", path.join(bindir, spec.triple .. "-g++"))
        set_toolset("as", path.join(bindir, spec.triple .. "-gcc"))
        set_toolset("ld", path.join(bindir, spec.triple .. "-g++"))
        set_toolset("ar", path.join(bindir, spec.triple .. "-ar"))
        set_toolset("objcopy", path.join(bindir, spec.triple .. "-objcopy"))
    toolchain_end()
end
