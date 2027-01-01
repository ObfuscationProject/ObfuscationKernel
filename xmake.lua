set_project("ObfuscationKernel")
set_version("0.1.0")

add_rules("mode.debug", "mode.release")
set_languages("c++23")

option("liblinux")
    set_default(false)
    set_showmenu(true)
    set_description("Run the experimental liblinux fixtures (x86_64 and aarch64)")
option_end()

option("liblinux_driver")
    set_default("")
    set_showmenu(true)
    set_description("Run this driver image or package instead of the fixture (needs --liblinux=y)")
option_end()

option("private_futex_peer_fixture")
    set_default(false)
    set_showmenu(true)
    set_description("Opt-in debug harness for the raw private futex peer ELF")
option_end()

option("native_pc8042_reboot")
    set_default(false)
    set_showmenu(true)
    set_description("Opt in to the bounded x86_64 PC/8042 terminal reset backend")
option_end()

option("native_qemu_piix4_poweroff")
    set_default(false)
    set_showmenu(true)
    set_description("Opt in to the bounded x86_64 QEMU PIIX4 PM terminal poweroff backend")
option_end()

option("native_exit_reports")
    set_default(false)
    set_showmenu(true)
    set_description("Print per-process exit accounting for guest qualification")
option_end()

option("memory_pressure")
    set_default(false)
    set_showmenu(true)
    set_description("Enable native pressure reclaim, compressed anonymous pages and OOM handling")
option_end()

option("native_cow_fork")
    set_default(true)
    set_showmenu(true)
    set_description("Share private pages copy-on-write at native fork; disable to copy them eagerly")
option_end()

option("private_signal_delivery_fixture")
    set_default(false)
    set_showmenu(true)
    set_description("Opt-in Debug diagnostics for the ordinary ten-profile native signal runtime")
option_end()

option("kernel_gui")
    set_default(false)
    set_showmenu(true)
    set_description("Enable the normal-mode kernel GUI desktop")
option_end()

option("ram_directory_index")
    set_default(false)
    set_showmenu(true)
    set_description("Use immutable RAM directory indexes for retained lookup")
option_end()

option("small_udp_pool")
    set_default(false)
    set_showmenu(true)
    set_description("Keep only the two guaranteed datagrams per UDP socket")
option_end()

option("smp_unlocked")
    set_default(true)
    set_showmenu(true)
    set_description("Run the native step and the unlocked syscall rows without the big kernel lock; n forces every row under it")
option_end()

option("x86_tsc_skew_test")
    set_default(false)
    set_showmenu(true)
    set_description("Debug x86_64 only: CPU 1 rewinds its TSC before bring-up's TSC handshake must correct it")
option_end()

option("smp_hotplug_test")
    set_default(false)
    set_showmenu(true)
    set_description("Debug x86_64/aarch64/rv64 only: once userland runs, CPU 0 stops and restarts the highest secondary CPU periodically")
option_end()

option("systoolchain_dir")
    set_showmenu(true)
    set_description("Use an existing SysToolchain installation instead of resolving the package")
option_end()

option("qemu_binary")
    set_showmenu(true)
    set_description("Explicit QEMU system executable for the configured architecture")
option_end()

option("smp_missing_test")
    set_default(false)
    set_showmenu(true)
    set_description("Debug only: withhold CPU 1 after discovery to exercise startup cancellation")
option_end()

option("smp32")
    set_default(false)
    set_showmenu(true)
    set_description("Enable secondary processors on supported 32-bit profiles (also selected by qemu_smp > 1)")
option_end()

option("qemu_smp")
    set_default("1")
    set_showmenu(true)
    set_description("QEMU vCPU count for the debug boot test; above 1 requires the hardware OK_SMP marker")
option_end()

if not get_config("systoolchain_dir") then
    add_repositories("obfuscation-repo https://github.com/ObfuscationProject/ObfuscationRepo.git")
    add_requires("systoolchain 0.1.1", {
        system = false,
        configs = {build_from_source = false}
    })
end


includes("xmake/arch.lua")

rule("ok-native-pc8042-reboot")
    on_load(function (target)
        assert(target:values("ok.arch") == "x86_64", "native_pc8042_reboot requires x86_64")
    end)
rule_end()

local function add_ok_terminal_reboot_policy()
    if get_config("native_pc8042_reboot") then
        add_rules("ok-native-pc8042-reboot")
        add_defines("OK_NATIVE_PC8042_REBOOT=1")
    end
end

rule("ok-native-qemu-piix4-poweroff")
    on_load(function (target)
        assert(target:values("ok.arch") == "x86_64", "native_qemu_piix4_poweroff requires x86_64")
    end)
rule_end()

local function add_ok_terminal_poweroff_policy()
    if get_config("native_qemu_piix4_poweroff") then
        add_rules("ok-native-qemu-piix4-poweroff")
        add_defines("OK_NATIVE_QEMU_PIIX4_POWEROFF=1")
    end
end

local function add_ok_native_fork_policy()
    if get_config("memory_pressure") then
        add_defines("OK_MEMORY_PRESSURE")
    end
    if get_config("native_cow_fork") then
        add_defines("OK_NATIVE_COW_FORK")
    end
end

rule("ok-x86-tsc-skew-test")
    on_load(function (target)
        assert(target:values("ok.arch") == "x86_64" and is_mode("debug"),
            "x86_tsc_skew_test requires an x86_64 Debug build")
    end)
rule_end()

local function add_ok_tsc_skew_test()
    if get_config("x86_tsc_skew_test") then
        add_rules("ok-x86-tsc-skew-test")
        add_defines("OK_X86_TSC_SKEW_TEST")
    end
end

rule("ok-smp-hotplug-test")
    on_load(function (target)
        local arch = target:values("ok.arch")
        assert((arch == "x86_64" or arch == "aarch64" or arch == "rv64") and is_mode("debug"),
            "smp_hotplug_test requires an x86_64, aarch64 or rv64 Debug build")
    end)
rule_end()

local function add_ok_smp_hotplug_test()
    if get_config("smp_hotplug_test") then
        add_rules("ok-smp-hotplug-test")
        add_defines("OK_SMP_HOTPLUG_TEST")
    end
end

local configured_arch_spec = ok_arch_spec(ok_current_arch())
local configured_toolchain_dir = get_config("systoolchain_dir")
local configured_qemu_binary = get_config("qemu_binary")
local configured_qemu_smp = get_config("qemu_smp")
local configured_mode = get_config("mode") or "release"

local function systoolchain_qemu(target, arch)
    local spec = configured_arch_spec
    if spec == nil then
        raise("QEMU is not configured for %s", arch)
    end
    if configured_qemu_binary then
        return path.absolute(configured_qemu_binary)
    end
    if configured_toolchain_dir then
        local qemu = path.join(path.absolute(configured_toolchain_dir), "bin", spec.qemu_system)
        if not os.isfile(qemu) then
            raise("local SysToolchain is missing QEMU: %s", qemu)
        end
        return qemu
    end
    local package = target:pkg("systoolchain")
    if package == nil then
        raise("the systoolchain package is not resolved")
    end
    local qemu = path.absolute(path.join(package:installdir(), "bin", spec.qemu_system))
    if not os.isfile(qemu) then
        raise("the systoolchain package is missing QEMU: %s", qemu)
    end
    return qemu
end

local function qemu_test_argv(target)
    local argv = {
        path.join(os.projectdir(), "scripts", "qemu_test.py"),
        "--arch", target:values("ok.arch"),
        "--kernel", path.join(target:targetdir(), "kernel.bin"),
        "--qemu", systoolchain_qemu(target, target:values("ok.arch"))
    }
    local cpus = tonumber(configured_qemu_smp or "1")
    if cpus == nil or cpus ~= math.floor(cpus) or cpus < 1 or cpus > 8 then
        raise("qemu_smp must be a CPU count from 1 to 8, got %s", tostring(configured_qemu_smp))
    end
    if cpus > 1 then
        table.insert(argv, "--smp")
        table.insert(argv, tostring(math.floor(cpus)))
    end
    if get_config("smp_missing_test") then
        table.insert(argv, "--missing-secondary")
    end
    -- The skewed CPU must then be found and corrected, not reported in sync.
    if get_config("x86_tsc_skew_test") then
        table.insert(argv, "--tsc-skew-test")
    end
    if get_config("liblinux") then
        table.insert(argv, "--liblinux")
        local driver = get_config("liblinux_driver")
        if driver and driver ~= "" then
            table.insert(argv, "--liblinux-driver")
            table.insert(argv, driver)
        end
    end
    return argv
end

function add_ok_kernel_sources(include_kernel_main)
    add_files("src/boot/raw_handoff.cpp", "src/boot/fdt.cpp", "src/boot/boot_memory.cpp", "src/boot/acpi_madt.cpp")
    add_files("src/core/*.cpp")
    -- Rescue applications are diagnostics: built with kernel_gui or debug test
    -- points; other builds link stand-ins that behave as never opened.
    if has_config("kernel_gui") or is_mode("debug") then
        add_files("src/rescue/*.cpp")
        add_files("src/rescue/shell/*.cpp")
    else
        add_files("src/rescue/disabled.cpp")
        add_defines("OK_DISABLE_RESCUE_APPS")
    end
    if not include_kernel_main then
        remove_files("src/core/kernel_main.cpp")
    end
    add_files("tests/kernel/debug/*.cpp")
    add_files("tests/kernel/points/*.cpp")
    add_files("tests/kernel/roadmap/*.cpp")
    add_files("src/driver/*.cpp")
    add_files("src/fs/*.cpp")
    add_files("src/gui/*.cpp")
    add_files("src/interrupt/*.cpp")
    add_files("src/ipc/*.cpp")
    add_files("src/memory/*.cpp")
    add_files("src/net/*.cpp")
    add_files("src/posix/*.cpp")
    add_files("src/sched/*.cpp")
    add_files("src/smp/*.cpp")
    if is_mode("debug") and has_config("smp_missing_test") then
        add_files("src/smp/bringup.cpp", {defines = "OK_SMP_MISSING_TEST"})
    end
    add_files("src/syscall/*.cpp")
    add_files("src/user/*.cpp")
    add_files("src/user/runtime/*.cpp")
    add_files("src/audio/*.cpp")
    add_files("src/window/*.cpp")
    add_ok_arch_files()
end

local function build_kernel_image(target)
        local arch = target:values("ok.arch")
        local image_format = target:values("ok.image_format")
        assert((arch == "arm32") == (image_format == "arm32-linux-image"),
            "arm32 requires the ARM-only arm32-linux-image format")
        local kernel_bin = path.join(target:targetdir(), "kernel.bin")
        if image_format == "elf" then
            os.cp(target:targetfile(), kernel_bin)
            return
        end
        local triple = assert(target:values("ok.triple"),
            "kernel.bin tools are not configured for %s", arch)
        local cxx = assert(target:tool("cxx"), "systoolchain C++ compiler is unavailable for %s", arch)
        local gcc = path.join(path.directory(cxx), triple .. "-gcc")
        local objcopy = path.join(path.directory(cxx), triple .. "-objcopy")
        local ld = path.join(path.directory(objcopy), triple .. "-ld")
        assert(os.isfile(ld), "systoolchain linker is unavailable: %s", ld)

        local payload_bin = path.join(target:targetdir(), "kernel_payload.bin")
        os.execv(objcopy, {"-O", "binary", target:targetfile(), payload_bin})

        if image_format == "arm32-linux-image" then
            os.execv("python3", {
                path.join(os.projectdir(), "tools", "export_sdk.py"), "validate-image",
                "--arch", arch, "--image-format", image_format, "--kernel-bin", payload_bin
            })
            os.cp(payload_bin, kernel_bin)
            return
        end
        if image_format == "linux-image" then
            os.cp(payload_bin, kernel_bin)
            return
        end
        assert(image_format == "bios-disk", "unsupported kernel image format: %s", image_format)

        local autogen = path.join(target:autogendir(), "boot")
        os.mkdir(autogen)

        local boot_object = path.join(autogen, "boot16.o")
        local boot_sector = path.join(autogen, "boot16.bin")
        os.execv(gcc, {"-c", path.join(os.projectdir(), "src/arch/x86_64/boot16.S"), "-o", boot_object})
        os.execv(ld, {"-Ttext=0x7c00", "--oformat=binary", boot_object, "-o", boot_sector})
        os.cp(boot_sector, path.join(target:targetdir(), "boot16.bin"))

        os.execv("python3", {"-B", path.join(os.projectdir(), "tools/bios_image.py"), boot_sector, payload_bin, kernel_bin})
end

-- Debug builds embed fixture modules for the in-guest loader and module
-- services checks (tests/kernel/points/module_loader_checks.hpp,
-- module_services_checks.hpp). They compile exactly as an SDK consumer
-- compiles a module: this target's flags plus the profile's module flags, then
-- `ld -r` into one relocatable object. "undeclared" is the consumer built
-- without its OK_MODULE_REQUIRES line.
local module_fixture_dir = path.join(os.projectdir(), "build", "module-fixtures", ok_current_arch(), configured_mode)
local module_fixture_flags = ok_module_cxxflags(ok_current_arch())
local module_fixture_ldflags = ok_module_ldflags(ok_current_arch())
local domain_dir = path.join(os.projectdir(), "build", "liblinux", ok_current_arch(), configured_mode)

-- A rule, since a function called from another script lacks the script scope's functions.
rule("ok.liblinux.fixtures")
    before_build(function (target)
        local cxx = assert(target:tool("cxx"), "systoolchain C++ compiler is unavailable")
        local prefix = path.join(path.directory(cxx), configured_arch_spec.triple)
        local argv = {"-B", path.join(os.projectdir(), "tools", "build_domain.py"),
                      domain_dir, prefix .. "-gcc", prefix .. "-ld", target:values("ok.arch")}
        local driver = get_config("liblinux_driver")
        if driver and driver ~= "" then
            table.join2(argv, {"--driver", path.absolute(driver, os.projectdir())})
        end
        os.vrunv("python3", argv)
    end)
rule_end()

local function build_module_fixtures(target)
    local arch = target:values("ok.arch")
    local cxx = assert(target:tool("cxx"), "systoolchain C++ compiler is unavailable for %s", arch)
    local ld = path.join(path.directory(cxx), configured_arch_spec.triple .. "-ld")
    local flags = {"-std=c++23"}
    for _, flag in ipairs(table.wrap(target:get("cxxflags"))) do table.insert(flags, flag) end
    for _, flag in ipairs(module_fixture_flags) do table.insert(flags, flag) end
    for _, define in ipairs(table.wrap(target:get("defines"))) do table.insert(flags, "-D" .. define) end
    table.insert(flags, "-I" .. path.join(os.projectdir(), "include"))
    os.mkdir(module_fixture_dir)
    local include = {}
    local fixtures = {
        {name = "provider", source = "provider.cpp"},
        {name = "consumer", source = "consumer.cpp"},
        {name = "undeclared", source = "consumer.cpp", defines = {"-DOK_MODULE_FIXTURE_UNDECLARED"}},
        {name = "memory", source = "memory.cpp"},
        {name = "mappings", source = "mappings.cpp"},
        {name = "tasks", source = "tasks.cpp"},
        {name = "files", source = "files.cpp"},
    }
    for _, fixture in ipairs(fixtures) do
        local name = fixture.name
        local object = path.join(module_fixture_dir, name .. ".o")
        local staged = path.join(module_fixture_dir, name .. ".okmod.new")
        local final = path.join(module_fixture_dir, name .. ".okmod")
        local argv = table.join(flags, fixture.defines or {},
            {"-c", path.join(os.projectdir(), "tests/kernel/modules", fixture.source), "-o", object})
        os.vrunv(cxx, argv)
        os.vrunv(ld, table.join({"-r"}, module_fixture_ldflags, {"-o", staged, object}))
        os.mv(staged, final)
        table.insert(include, string.format(
            "// %s sha256=%s\n    .balign 16\n    .globl ok_module_fixture_%s_begin\nok_module_fixture_%s_begin:\n" ..
            "    .incbin \"%s\"\n    .globl ok_module_fixture_%s_end\nok_module_fixture_%s_end:\n",
            name, hash.sha256(final), name, name, final, name, name))
    end
    -- The image hashes make a changed image a changed preprocessed source.
    local text = table.concat(include)
    local generated = path.join(module_fixture_dir, "fixtures.inc")
    if not os.isfile(generated) or io.readfile(generated) ~= text then
        io.writefile(generated, text)
    end
end

target("okernel")
    set_kind("static")
    set_languages("c++23")
    set_values("ok.arch", ok_current_arch())
    add_ok_freestanding_toolchain()
    add_ok_freestanding_arch_flags()
    add_ok_kernel_sources(false)
    if has_config("liblinux") then
        add_files("src/domain/*.cpp")
        if ok_current_arch() == "x86_64" or ok_current_arch() == "aarch64" then
            add_defines("OK_LIBLINUX_NET")
            local backend = "src/arch/" .. ok_current_arch() .. "/domain"
            add_files(backend .. ".cpp", backend .. ".S")
            add_includedirs(domain_dir)
            add_rules("ok.liblinux.fixtures")
            if get_config("liblinux_driver") and get_config("liblinux_driver") ~= "" then
                add_defines("OK_LIBLINUX_DRIVER")
            end
        end
    end
    if has_config("ram_directory_index") then
        add_defines("OK_RAM_DIRECTORY_INDEX")
    end
    add_includedirs("include", {public = true})
    add_cxxflags(
        "-ffreestanding",
        "-fno-exceptions",
        "-fno-stack-protector",
        "-fno-use-cxa-atexit",
        "-fno-threadsafe-statics",
        "-frtti",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wduplicated-cond",
        "-Wpedantic",
        {force = true}
    )
    add_defines("OK_KERNEL_FREESTANDING")
    add_defines("OK_NATIVE_SIGNAL_RUNTIME")
    if ok_current_arch() == "mips64" then
        -- Signal admission precedes compiled hard-float C++ in both modes.
        add_asflags("-DOK_NATIVE_SIGNAL_RUNTIME", {force = true})
    end
    add_ok_arch_profile()
    add_ok_terminal_reboot_policy()
    add_ok_terminal_poweroff_policy()
    add_ok_native_fork_policy()
    if get_config("native_exit_reports") then
        add_defines("OK_NATIVE_EXIT_REPORTS")
    end
    add_ok_tsc_skew_test()
    add_ok_smp_hotplug_test()
    add_ok_debug_test_points()
    add_ok_debug_lock_checks()
    add_ok_smp_unlocked()
    if has_config("small_udp_pool") then
        add_defines("OK_SMALL_UDP_POOL")
    end
    if get_config("private_futex_peer_fixture") and is_mode("debug") then
        add_defines("OK_PRIVATE_FUTEX_PEER_FIXTURE")
    end
    if get_config("private_signal_delivery_fixture") then
        on_load(function (target)
            assert(is_mode("debug") and (target:values("ok.arch") == "i386" or target:values("ok.arch") == "x86_64" or target:values("ok.arch") == "aarch64" or target:values("ok.arch") == "arm32" or target:values("ok.arch") == "rv32" or target:values("ok.arch") == "rv64" or target:values("ok.arch") == "loongarch64" or target:values("ok.arch") == "mips" or target:values("ok.arch") == "mips64" or target:values("ok.arch") == "ppc"), "signal delivery fixture requires i386/x86_64/AArch64/ARM32/RV32/RV64/LoongArch64/MIPS o32/MIPS64 n64/PPC32 Debug")
        end)
        add_defines("OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE")
        if ok_current_arch() == "mips64" and is_mode("debug") then
            -- n64 admission must reach assembly before hard-float C++ boot.
            add_asflags("-DOK_PRIVATE_SIGNAL_DELIVERY_FIXTURE", "-DOK_ENABLE_TEST_POINTS", {force = true})
        end
    end
    add_ok_kernel_gui_option()
    if is_mode("debug") then
        add_files("tests/kernel/modules/fixtures.S")
        add_asflags('-DOK_MODULE_FIXTURE_INCLUDE="' .. path.join(module_fixture_dir, "fixtures.inc") .. '"',
                    {force = true})
        before_build(build_module_fixtures)
    end
    add_tests("profile")
    on_test(function (target)
        print("freestanding profile compiled for " .. target:values("ok.arch"))
        return true
    end)
target_end()

target("okernel_image")
    set_kind("binary")
    set_languages("c++23")
    set_filename("kernel.elf")
    set_values("ok.arch", ok_current_arch())
    add_deps("okernel")
    -- kernel-sdk derives the image again from the same ELF: it waits for this
    -- target's after_build instead of writing the same files beside it.
    set_policy("build.fence", true)
    -- mode.release strips every symbol, but tools/export_sdk.py finds the
    -- module export table by its symbols. Where kernel.bin is the ELF itself, it
    -- keeps them too; the OS strips its own distribution kernel.
    if is_mode("release") then set_strip("debug") end
    add_ok_freestanding_toolchain()
    add_ok_freestanding_arch_flags()
    add_files("src/core/kernel_main.cpp")
    if has_config("liblinux") then
        add_defines("OK_LIBLINUX")
    end
    add_ok_boot_files()
    add_includedirs("include")
    add_cxxflags(
        "-ffreestanding",
        "-fno-exceptions",
        "-fno-stack-protector",
        "-fno-use-cxa-atexit",
        "-fno-threadsafe-statics",
        "-fno-pic",
        "-fno-pie",
        "-fno-asynchronous-unwind-tables",
        "-frtti",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
        {force = true}
    )
    add_asflags("-ffreestanding", "-fno-pic", "-fno-pie", {force = true})
    add_ldflags(
        "-nostdlib",
        "-static",
        "-no-pie",
        "-Wl,--build-id=none",
        "-Wl,-z,max-page-size=0x1000",
        {force = true}
    )
    after_load(function (target)
        local linker_script = target:values("ok.linker_script")
        if linker_script then
            target:add("ldflags", "-Wl,-T," .. linker_script, {force = true})
        end
    end)
    add_syslinks("gcc")
    add_defines("OK_KERNEL_FREESTANDING")
    add_defines("OK_NATIVE_SIGNAL_RUNTIME")
    if ok_current_arch() == "mips64" then
        -- Signal admission precedes compiled hard-float C++ in both modes.
        add_asflags("-DOK_NATIVE_SIGNAL_RUNTIME", {force = true})
    end
    add_ok_arch_profile()
    add_ok_terminal_reboot_policy()
    add_ok_terminal_poweroff_policy()
    add_ok_native_fork_policy()
    if get_config("native_exit_reports") then
        add_defines("OK_NATIVE_EXIT_REPORTS")
    end
    add_ok_tsc_skew_test()
    add_ok_smp_hotplug_test()
    add_ok_debug_test_points()
    add_ok_debug_lock_checks()
    add_ok_smp_unlocked()
    if has_config("small_udp_pool") then
        add_defines("OK_SMALL_UDP_POOL")
    end
    if get_config("private_futex_peer_fixture") and is_mode("debug") then
        add_defines("OK_PRIVATE_FUTEX_PEER_FIXTURE")
    end
    if get_config("private_signal_delivery_fixture") then
        on_load(function (target)
            assert(is_mode("debug") and (target:values("ok.arch") == "i386" or target:values("ok.arch") == "x86_64" or target:values("ok.arch") == "aarch64" or target:values("ok.arch") == "arm32" or target:values("ok.arch") == "rv32" or target:values("ok.arch") == "rv64" or target:values("ok.arch") == "loongarch64" or target:values("ok.arch") == "mips" or target:values("ok.arch") == "mips64" or target:values("ok.arch") == "ppc"), "signal delivery fixture requires i386/x86_64/AArch64/ARM32/RV32/RV64/LoongArch64/MIPS o32/MIPS64 n64/PPC32 Debug")
        end)
        add_defines("OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE")
        if ok_current_arch() == "mips64" and is_mode("debug") then
            -- n64 admission must reach assembly before hard-float C++ boot.
            add_asflags("-DOK_PRIVATE_SIGNAL_DELIVERY_FIXTURE", "-DOK_ENABLE_TEST_POINTS", {force = true})
        end
    end
    add_ok_kernel_gui_option()
    if ok_arch_spec(ok_current_arch()).boot_source ~= nil then
        add_tests("qemu")
    end
    after_build(build_kernel_image)
    on_run(function (target)
        os.execv("python3", qemu_test_argv(target))
    end)
    on_test(function (target)
        local code = os.execv("python3", qemu_test_argv(target), {try = true})
        return code == 0
    end)
target_end()

target("kernel-sdk")
    set_kind("phony")
    set_default(false)
    add_deps("okernel_image")
    on_build(function (target)
        import("core.project.project")
        local image = project.target("okernel_image")
        local core = project.target("okernel")
        -- Re-derive the distributable image from the exact linked ELF, even
        -- when an earlier interrupted build left an older kernel.bin behind.
        build_kernel_image(image)
        local arch = image:values("ok.arch")
        local spec = configured_arch_spec
        local mode = configured_mode
        local compiler = image:tool("cxx")
        local argv = {
            "-B",
            path.join(os.projectdir(), "tools", "export_sdk.py"),
            "--output", path.join(os.projectdir(), "build", "sdk", arch, mode),
            "--headers", path.join(os.projectdir(), "include"),
            "--library", core:targetfile(),
            "--linker-script", image:values("ok.linker_script"),
            "--kernel-bin", path.join(image:targetdir(), "kernel.bin"),
            "--kernel-elf", image:targetfile(),
            "--compiler", compiler,
            "--ar", path.join(path.directory(compiler), spec.triple .. "-ar"),
            "--arch", arch, "--mode", mode, "--triple", spec.triple,
            "--image-format", image:values("ok.image_format"),
        }
        if image:values("ok.image_format") == "bios-disk" then
            table.insert(argv, "--boot-sector")
            table.insert(argv, path.join(image:targetdir(), "boot16.bin"))
        end
        for _, object in ipairs(image:objectfiles()) do
            table.insert(argv, "--boot-object")
            table.insert(argv, object)
        end
        for _, flag in ipairs(image:get("cxxflags") or {}) do
            table.insert(argv, "--cxxflag=" .. flag)
        end
        for _, flag in ipairs(image:get("asflags") or {}) do
            table.insert(argv, "--asflag=" .. flag)
        end
        for _, flag in ipairs(spec.freestanding_ldflags or {}) do
            table.insert(argv, "--ldflag=" .. flag)
        end
        local exported = {}
        for _, define in ipairs(table.wrap(image:get("defines"))) do
            exported[define] = true
            table.insert(argv, "--define=" .. define)
        end
        -- A macro only the library sees gives a header two meanings. These
        -- select sources and are in no exported header.
        local private = {OK_DISABLE_RESCUE_APPS = true, OK_RAM_DIRECTORY_INDEX = true,
                         OK_LIBLINUX_NET = true, OK_LIBLINUX_DRIVER = true}
        for _, define in ipairs(table.wrap(core:get("defines"))) do
            assert(exported[define] or private[define], "the kernel library's " .. define .. " is missing from the SDK")
        end
        for _, flag in ipairs(module_fixture_flags) do
            table.insert(argv, "--module-cxxflag=" .. flag)
        end
        for _, flag in ipairs(module_fixture_ldflags) do
            table.insert(argv, "--module-ldflag=" .. flag)
        end
        os.execv("python3", argv)
    end)
target_end()

includes("xmake/tasks.lua")
