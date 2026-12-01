/** @file runtime_test.cpp
 * @brief Runtime-module rejection paths and architecture/ABI safety checks.
 */
#include <elf.h>
#include <gtest/gtest.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <runtime/compatibility.hpp>
#include <runtime/elf_runtime.hpp>
#include <string>
#include <utils/bash_utils.hpp>

namespace {
    namespace fs = std::filesystem;

    fs::path runtime_directory(const std::string& name) {
        const auto path = fs::temp_directory_path() /
                          ("kez-runtime-cpp-" + std::to_string(getpid()) + "-" + name);
        fs::remove_all(path);
        fs::create_directories(path);
        return path;
    }

    RuntimeOptions runtime_options(const fs::path& prefix) {
        RuntimeOptions options;
        options.prefix = prefix;
        options.system = std::getenv("KEZ_SYSTEM");
        return options;
    }

    void write_foreign_dynamic_elf(const fs::path& path, bool shared = false) {
        Elf32_Ehdr header {};
        std::copy(ELFMAG, ELFMAG + SELFMAG, header.e_ident);
        header.e_ident[EI_CLASS] = ELFCLASS32;
        header.e_ident[EI_DATA]  = ELFDATA2LSB;
        header.e_type            = shared ? ET_DYN : ET_EXEC;
        header.e_machine         = EM_386;
        header.e_phoff           = sizeof(header);
        header.e_phentsize       = sizeof(Elf32_Phdr);
        header.e_phnum           = 1;
        Elf32_Phdr program {};
        const std::string interpreter = "/lib/ld-linux.so.2";
        program.p_type                = shared ? PT_DYNAMIC : PT_INTERP;
        program.p_offset              = sizeof(header) + sizeof(program);
        program.p_filesz              = shared ? sizeof(Elf32_Dyn) : interpreter.size() + 1;
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        output.write(reinterpret_cast<const char*>(&program), sizeof(program));
        if (shared) {
            const Elf32_Dyn entry {};
            output.write(reinterpret_cast<const char*>(&entry), sizeof(entry));
        } else {
            output.write(interpreter.c_str(), interpreter.size() + 1);
        }
    }

    TEST(Runtime, VendorModePreservesForeignHelpersButRejectsForeignPublicLibraries) {
        const auto directory = runtime_directory("vendor-foreign");
        fs::create_directories(directory / "tools");
        fs::create_directories(directory / "lib");
        const auto helper = directory / "tools/remote";
        write_foreign_dynamic_elf(helper);
        auto options   = runtime_options(directory);
        options.vendor = true;
        EXPECT_EQ(normalize_runtime(options), 0U);
        const auto report = audit_runtime(options);
        EXPECT_TRUE(report.violations.empty());
        ASSERT_EQ(report.foreign_files.size(), 1U);
        EXPECT_EQ(report.foreign_files[0], helper.string());
        EXPECT_EQ(report.preserved_files, std::vector<std::string> {helper.string()});
        EXPECT_EQ(report.checked_files, 0U);
        write_foreign_dynamic_elf(directory / "lib/libforeign.so", true);
        EXPECT_EXIT(normalize_runtime(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "foreign dynamic ELF");
        EXPECT_FALSE(audit_runtime(options).violations.empty());
        fs::remove_all(directory);
    }

    TEST(Runtime, PlatformPreflightRejectsKernelArchitectureAndCpuMismatches) {
        const auto directory = runtime_directory("platform");
        fs::create_directories(directory / "share/kez");
        struct utsname host {};
        ASSERT_EQ(uname(&host), 0);
        auto contract = [&](const std::string& machine, const std::string& kernel,
                            const std::string& isa) {
            std::ofstream(directory / "share/kez/compatibility.conf")
                << "format=1\nmachine=" << machine << "\nminimum_kernel=" << kernel
                << "\ncpu_baseline=" << isa << "\nimage_id=fixture\n";
        };
#if defined(__x86_64__)
        const std::string isa = "x86-64";
#else
        const std::string isa = "armv8-a";
#endif
        contract(host.machine, "4.18", isa);
        check_runtime_platform(directory);
        contract("other", "4.18", isa);
        EXPECT_EXIT(check_runtime_platform(directory), testing::ExitedWithCode(EXIT_FAILURE),
                    "architecture mismatch");
        contract(host.machine, "9999.0", isa);
        EXPECT_EXIT(check_runtime_platform(directory), testing::ExitedWithCode(EXIT_FAILURE),
                    "requires Linux");
        contract(host.machine, "4.18", "unknown-isa");
        EXPECT_EXIT(check_runtime_platform(directory), testing::ExitedWithCode(EXIT_FAILURE),
                    "CPU baseline");
        fs::remove_all(directory);
    }

    TEST(Runtime, ProfileIdentityRequiresExplicitRevalidationAfterBaseOrRuntimeChanges) {
        const auto directory = runtime_directory("identity");
        const auto system    = directory / "system";
        fs::create_directories(system / "lib");
        fs::create_directories(system / "lib64");
        fs::create_directories(system / "share/kez");
        const fs::path actual = std::getenv("KEZ_SYSTEM");
        fs::create_symlink(actual / "lib/libc.so.6", system / "lib/libc.so.6");
        fs::create_symlink(actual / "lib64/libstdc++.so.6", system / "lib64/libstdc++.so.6");
        fs::create_symlink(actual / "lib64/libgcc_s.so.1", system / "lib64/libgcc_s.so.1");
        const auto contract = system / "share/kez/compatibility.conf";
        std::ofstream(contract) << "image_id=first\n";
        runtime_profile_identity(directory / "profile", system, system, true);
        runtime_profile_identity(directory / "profile", system, system, false);
        std::ofstream(contract) << "image_id=second\n";
        EXPECT_EXIT(runtime_profile_identity(directory / "profile", system, system, false),
                    testing::ExitedWithCode(EXIT_FAILURE), "Runtime identity changed");
        runtime_profile_identity(directory / "profile", system, system, true, true);
        runtime_profile_identity(directory / "profile", system, system, false);
        const auto alternate = directory / "alternate/lib64";
        fs::create_directories(alternate);
        for (const auto& name : {"libstdc++.so.6", "libgcc_s.so.1"})
            fs::create_symlink(actual / "lib64" / name, alternate / name);
        runtime_profile_identity(directory / "profile", system, alternate.parent_path(), true,
                                 true);
        // Module loading follows the recorded selection, independently of the
        // global compiler setting used for a later unrelated installation.
        runtime_profile_identity(directory / "profile", system, {}, false);
        EXPECT_EXIT(runtime_profile_identity(directory / "profile", system, system, false),
                    testing::ExitedWithCode(EXIT_FAILURE), "Runtime identity changed");
        fs::remove_all(directory);
    }

    TEST(Runtime, CompilerProfileAcceptsAnInstallationWithoutOptionalLanguages) {
        const auto directory = runtime_directory("compiler-languages");
        fs::create_directories(directory / "compiler/bin");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        fs::create_symlink(system / "bin/gcc", directory / "compiler/bin/gcc");
        EXPECT_EQ(run_compatibility_cli({"create-toolchain", (directory / "profile").string(),
                                         "--system", system.string(), "--compiler-kind", "gnu",
                                         "--compiler-prefix", (directory / "compiler").string()}),
                  0);
        EXPECT_TRUE(fs::is_regular_file(directory / "profile/bin/cc"));
        EXPECT_FALSE(fs::exists(directory / "profile/bin/fc"));
        fs::remove_all(directory);
    }

    TEST(Runtime, PrivateGccCxxHeadersMatchTheLoadedGlibc) {
        const auto directory  = runtime_directory("cxx-headers");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        const auto source     = directory / "headers.cpp";
        std::ofstream(source) << R"(
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <gnu/libc-version.h>
int main() {
    char headers[32];
    std::snprintf(headers, sizeof(headers), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
#if __GLIBC_PREREQ(2, 36)
    (void)arc4random();
#endif
    return std::strcmp(headers, gnu_get_libc_version());
}
)";
        const auto executable = directory / "probe";
        const auto command    = shell_single_quote((system / "bin/g++").string()) +
                                " -I/usr/include " + shell_single_quote(source.string()) + " -o " +
                                shell_single_quote(executable.string());
        ASSERT_EQ(std::system(command.c_str()), 0);
        EXPECT_EQ(std::system(shell_single_quote(executable.string()).c_str()), 0);
        fs::remove_all(directory);
    }

    TEST(Runtime, ClangProfileIncludesNativeTargetLibrariesAndPreservesFortranFlags) {
        const auto directory  = runtime_directory("clang-runtime-dirs");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        const auto compiler   = directory / "compiler";
        const auto native     = compiler / "lib/native-target";
        const auto foreign    = compiler / "lib/foreign-target";
        fs::create_directories(compiler / "bin");
        fs::create_directories(native);
        fs::create_directories(foreign);
        fs::create_symlink(system / "bin/gcc", compiler / "bin/clang");
        fs::create_symlink(system / "bin/gfortran", compiler / "bin/flang");
        fs::copy_file(system / "lib/libm.so.6", native / "libomp.so");
        fs::copy_file(system / "lib/libm.so.6", foreign / "libomp.so");
        const auto info             = read_runtime_elf(foreign / "libomp.so");
        const std::uint16_t machine = info.machine == EM_X86_64 ? EM_AARCH64 : EM_X86_64;
        std::fstream object(foreign / "libomp.so", std::ios::in | std::ios::out | std::ios::binary);
        object.seekp(offsetof(Elf64_Ehdr, e_machine));
        object.write(reinterpret_cast<const char*>(&machine), sizeof(machine));
        object.close();
        const auto profile = directory / "profile";
        ASSERT_EQ(run_compatibility_cli({"create-toolchain", profile.string(), "--system",
                                         system.string(), "--compiler-kind", "clang",
                                         "--compiler-prefix", compiler.string()}),
                  0);
        std::ifstream input(profile / "bin/fc");
        const std::string wrapper((std::istreambuf_iterator<char>(input)), {});
        EXPECT_NE(wrapper.find("-Wl,-rpath," + native.string()), std::string::npos);
        EXPECT_EQ(wrapper.find(foreign.string()), std::string::npos);
        EXPECT_NE(wrapper.find("--gcc-toolchain=" + system.string()), std::string::npos);
        EXPECT_EQ(wrapper.find("-idirafter"), std::string::npos);
        fs::remove_all(directory);
    }

    TEST(Runtime, VendorLibraryDirectoryCannotEscapeItsPrefix) {
        const auto directory = runtime_directory("vendor-escape");
        fs::create_directory_symlink("/usr/lib64", directory / "lib");
        auto options   = runtime_options(directory);
        options.vendor = true;
        EXPECT_EXIT(normalize_runtime(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "Vendor library directory escapes its prefix");
        fs::remove_all(directory);
    }

    TEST(Runtime, VendorImportRootMustBeOwned) {
        const auto directory = runtime_directory("vendor-import-root");
        auto options         = runtime_options(directory);
        options.import_roots.emplace_back("/usr");
        EXPECT_EXIT(prepare_runtime_options(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "Vendor import root escapes Kez");
        fs::remove_all(directory);
    }

    TEST(Runtime, VendorDependenciesRequireVendorModeAndAnOwnedSource) {
        const auto directory = runtime_directory("vendor-dependencies");
        auto options         = runtime_options(directory);
        options.vendor_libraries.emplace_back(options.system / "lib/libm.so.6");
        EXPECT_EXIT(prepare_runtime_options(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "requires --vendor");
        options.vendor           = true;
        options.vendor_libraries = {"/usr/lib64/libm.so.6"};
        EXPECT_EXIT(prepare_runtime_options(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "escapes Kez");
        fs::remove_all(directory);
    }

    TEST(Runtime, RejectsTruncatedElfMetadata) {
        const auto directory = runtime_directory("truncated");
        const auto path      = directory / "broken";
        std::ofstream(path, std::ios::binary).write(ELFMAG, SELFMAG);
        EXPECT_EXIT(read_runtime_elf(path), testing::ExitedWithCode(EXIT_FAILURE),
                    "truncated ELF header");
        fs::remove_all(directory);
    }

    TEST(Runtime, RejectsForeignArchitectureBeforePatchingAnyFiles) {
        const auto directory = runtime_directory("foreign");
        const auto native    = directory / "a-native";
        const auto foreign   = directory / "z-foreign";
        fs::copy_file("/usr/bin/true", native);
        write_foreign_dynamic_elf(foreign);
        const auto before = read_runtime_elf(native);
        EXPECT_EQ(read_runtime_elf(foreign).elf_class, ELFCLASS32);
        const auto options = runtime_options(directory);
        EXPECT_EXIT(normalize_runtime(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "foreign dynamic ELF");
        EXPECT_EQ(read_runtime_elf(native).interpreter, before.interpreter);
        EXPECT_EQ(read_runtime_elf(native).rpath, before.rpath);
        const auto report = audit_runtime(options);
        ASSERT_EQ(report.foreign_files.size(), 1U);
        EXPECT_EQ(report.foreign_files[0], foreign.string());
        EXPECT_FALSE(report.violations.empty());
        fs::remove_all(directory);
    }

    TEST(Runtime, ExplicitForeignOptOutStillReportsSkippedTargets) {
        const auto directory = runtime_directory("cross-target");
        write_foreign_dynamic_elf(directory / "remote-tool");
        auto options         = runtime_options(directory);
        options.skip_foreign = true;
        EXPECT_EQ(normalize_runtime(options), 0U);
        const auto report = audit_runtime(options);
        EXPECT_EQ(report.foreign_files.size(), 1U);
        EXPECT_TRUE(report.violations.empty());
        EXPECT_EQ(read_runtime_elf(directory / "remote-tool").interpreter, "/lib/ld-linux.so.2");
        fs::remove_all(directory);
    }

    TEST(Runtime, RejectsPrivateSearchDirectoryOutsideDeclaredRoots) {
        const auto directory = runtime_directory("search-root");
        auto options         = runtime_options(directory);
        options.library_directories.emplace_back("/usr/lib64");
        EXPECT_EXIT(prepare_runtime_options(options), testing::ExitedWithCode(EXIT_FAILURE),
                    "Private library directory escapes Kez");
        fs::remove_all(directory);
    }

    TEST(Runtime, DoesNotAddDynamicMetadataToStaticRuntimeTool) {
        const auto directory = runtime_directory("static");
        const auto path      = directory / "static-runtime";
        fs::copy_file(fs::path(KEZ_SOURCE_DIR) / "bin/kez_runtime", path);
        const auto size = fs::file_size(path);
        EXPECT_FALSE(read_runtime_elf(path).dynamic);
        EXPECT_EQ(normalize_runtime(runtime_options(directory)), 0U);
        EXPECT_EQ(fs::file_size(path), size);
        EXPECT_TRUE(read_runtime_elf(path).rpath.empty());
        fs::remove_all(directory);
    }

    TEST(Runtime, RejectsUnknownExternalBoundary) {
        EXPECT_EXIT(runtime_external_libraries("anything"), testing::ExitedWithCode(EXIT_FAILURE),
                    "Unknown external runtime boundary");
    }

    TEST(Runtime, NativeVendorExecutableRunsAfterNormalizationDespiteInheritedOverrides) {
        const auto directory = runtime_directory("native-vendor");
        const auto program   = directory / "vendor executable";
        fs::copy_file("/usr/bin/true", program);
        const auto options = runtime_options(directory);
        EXPECT_EQ(normalize_runtime(options), 1U);
        const auto info = read_runtime_elf(program);
        EXPECT_EQ(info.interpreter, runtime_loader(options.system).string());
        EXPECT_TRUE(info.no_default_lib);
        EXPECT_EXIT(
            {
                setenv("LD_LIBRARY_PATH", "/nonexistent-host-libraries", 1);
                setenv("LD_PRELOAD", "/nonexistent-host-preload.so", 1);
                const auto audit = audit_runtime(options);
                exit(audit.violations.empty() ? 0 : 1);
            },
            testing::ExitedWithCode(0), "");
        const auto child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            execl(program.c_str(), program.c_str(), nullptr);
            _exit(127);
        }
        int status;
        ASSERT_EQ(waitpid(child, &status, 0), child);
        EXPECT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
        fs::remove_all(directory);
    }
}  // namespace
