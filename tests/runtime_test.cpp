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
#include <runtime/compiler.hpp>
#include <runtime/compiler_wrapper.hpp>
#include <runtime/elf_runtime.hpp>
#include <runtime/native_compiler.hpp>
#include <string>
#include <utils/bash_utils.hpp>
#include <utils/file_utils.hpp>
#include <utils/process.hpp>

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

    TEST(Runtime, HeaderOnlyElfChecksRetainArchitectureWithoutReadingDynamicMetadata) {
        const fs::path system = std::getenv("KEZ_SYSTEM");
        const auto path       = system / "lib64/libstdc++.so.6";
        const auto full       = read_runtime_elf(path);
        const auto header     = read_runtime_elf(path, true);
        EXPECT_TRUE(header.elf);
        EXPECT_EQ(header.elf_class, full.elf_class);
        EXPECT_EQ(header.machine, full.machine);
        EXPECT_EQ(header.type, full.type);
        EXPECT_TRUE(header.needed.empty());
        EXPECT_TRUE(header.soname.empty());
        EXPECT_FALSE(full.needed.empty());

        const auto directory = runtime_directory("elf-header-only");
        Elf64_Ehdr partial {};
        std::copy(ELFMAG, ELFMAG + SELFMAG, partial.e_ident);
        partial.e_ident[EI_CLASS] = ELFCLASS64;
        partial.e_ident[EI_DATA]  = ELFDATA2LSB;
        partial.e_type            = ET_DYN;
        partial.e_machine         = full.machine;
        partial.e_phoff           = sizeof(partial);
        partial.e_phentsize       = sizeof(Elf64_Phdr);
        partial.e_phnum           = 1;
        const auto truncated      = directory / "partial.so";
        std::ofstream(truncated, std::ios::binary)
            .write(reinterpret_cast<const char*>(&partial), sizeof(partial));
        EXPECT_EQ(read_runtime_elf(truncated, true).machine, full.machine);
        EXPECT_EXIT(read_runtime_elf(truncated), testing::ExitedWithCode(EXIT_FAILURE),
                    "Truncated ELF metadata");
        fs::resize_file(truncated, EI_NIDENT);
        EXPECT_EXIT(read_runtime_elf(truncated, true), testing::ExitedWithCode(EXIT_FAILURE),
                    "Truncated ELF metadata");
        fs::remove_all(directory);
    }

    TEST(Runtime, GccRuntimeSelectorsShareConfiguredStorageAndCanonicalPrefixes) {
        const auto directory  = runtime_directory("gcc-runtime-choice");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        const auto storage    = directory / "custom-compilers";
        const auto compiler   = storage / "gcc-99/gcc";
        EXPECT_EQ(gcc_runtime_prefix("gcc@99", system, storage), compiler);
        fs::create_directories(compiler / "bin");
        fs::create_symlink(system / "bin/gcc", compiler / "bin/gcc");
        fs::create_directory_symlink(system / "lib64", compiler / "lib64");
        EXPECT_EQ(resolve_gcc_runtime("gcc@99", system, {}, storage), compiler);
        EXPECT_EQ(gcc_runtime_prefix(compiler.parent_path().string(), system), compiler);
        fs::create_directory_symlink(compiler, directory / "alias");
        EXPECT_EQ(gcc_runtime_prefix((directory / "alias").string(), system), compiler);
        for (const auto invalid : {"gcc@", "gcc@..", "gcc@../../other", "gcc-12/other"})
            EXPECT_EXIT(gcc_runtime_prefix(invalid, system), testing::ExitedWithCode(EXIT_FAILURE),
                        "Invalid GCC runtime version");
        fs::remove_all(directory);
    }

    TEST(Runtime, CompilerProfileAcceptsAnInstallationWithoutOptionalLanguages) {
        const auto directory = runtime_directory("compiler-languages");
        fs::create_directories(directory / "compiler/bin");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        fs::create_symlink(system / "bin/gcc", directory / "compiler/bin/gcc");
        CompilerEnvironment selection;
        selection.system   = system;
        selection.compiler = directory / "compiler";
        const auto values  = compiler_environment_values(selection);
        EXPECT_EQ(values.at("CC"), (selection.compiler / "bin/gcc").string());
        EXPECT_TRUE(values.at("FC").empty());
        EXPECT_FALSE(fs::exists(directory / "profile"));
        fs::remove_all(directory);
    }

    TEST(Runtime, CompilerLaunchersPreserveAliasesAndOriginalDriverBytes) {
        const auto directory  = runtime_directory("compiler-aliases");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        fs::create_directories(directory / "bin");
        std::ofstream(directory / "driver.c") << "#include <stdio.h>\n#include <stdlib.h>\n"
                                                 "int main(int argc, char **argv) { puts(argv[0]); "
                                                 "puts(getenv(\"KEZ_CXX_RUNTIME\")); }\n";
        const auto compiled =
            run_process({(system / "bin/gcc").string(), (directory / "driver.c").string(), "-o",
                         (directory / "original").string()});
        ASSERT_EQ(compiled.status, 0) << compiled.output;
        const auto original = read_file((directory / "original").string());
        for (const auto name : {"clang-99", "aof-99"}) {
            write_file(directory / "bin" / name, original);
            fs::permissions(directory / "bin" / name, fs::perms::owner_exec, fs::perm_options::add);
        }
        fs::create_symlink("clang-99", directory / "bin/clang");
        fs::create_symlink("clang", directory / "bin/clang++");
        fs::create_symlink("clang", directory / "bin/flang");
        fs::create_symlink("aof-99", directory / "bin/aof");
        fs::create_symlink("aof", directory / "bin/flang-new");
        fs::create_symlink("bin/clang", directory / "external-cc");
        install_compiler_wrappers("clang", directory, system, system);
        for (const auto name : {"bin/clang", "bin/clang++", "bin/flang", "bin/clang-99", "bin/aof",
                                "bin/aof-99", "bin/flang-new", "external-cc"}) {
            const auto driver = directory / name;
            const auto result = run_process(
                {"/usr/bin/env", "KEZ_CXX_RUNTIME=system", driver.string(), "--version"});
            EXPECT_EQ(result.status, 0) << result.output;
            const auto public_path =
                std::string(name) == "external-cc" ? directory / "bin/clang" : driver;
            EXPECT_EQ(result.output,
                      public_path.string() + '\n' + fs::canonical(system).string() + '\n');
        }
        for (const auto name : {"clang", "clang++", "flang", "flang-new", "aof"})
            EXPECT_TRUE(
                read_file((directory / "bin" / (".kez-real-" + std::string(name))).string()) ==
                original)
                << name;
        const auto modified = fs::last_write_time(directory / "bin/clang");
        normalize_runtime(runtime_options(directory), true);
        install_compiler_wrappers("clang", directory, system, system);
        EXPECT_EQ(fs::last_write_time(directory / "bin/clang"), modified);
        fs::remove_all(directory);
    }

    TEST(Runtime, NativeDefaultsPreserveVendorConfigurationAndExecutableBytes) {
        const auto directory  = runtime_directory("native-defaults");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        for (const auto kind : {"clang", "intel", "nvhpc"}) {
            const auto compiler = directory / kind;
            fs::create_directories(compiler / "bin");
            const auto tools = native_compiler_drivers(kind);
            for (const auto& name : tools) {
                std::ofstream(compiler / "bin" / name) << "original vendor executable\n";
                if (std::string(kind) != "nvhpc")
                    std::ofstream(compiler / "bin" / (name + ".cfg")) << "# original options\n";
            }
            if (std::string(kind) == "nvhpc")
                std::ofstream(compiler / "bin/siterc") << "# original options\n";
            configure_native_compiler(kind, compiler, system);
            const auto config =
                compiler / "bin" / (std::string(kind) == "nvhpc" ? "siterc" : tools[0] + ".cfg");
            std::ifstream input(config);
            const std::string contents((std::istreambuf_iterator<char>(input)), {});
            EXPECT_EQ(contents.find("# original options\n"), 0U);
            EXPECT_NE(contents.find("# Begin Kez native compiler runtime"), std::string::npos);
            if (std::string(kind) == "nvhpc") {
                EXPECT_NE(contents.find("nodefaultlib"), std::string::npos);
            } else {
                EXPECT_EQ(contents.find("-rpath"), std::string::npos);
            }
            const auto time = fs::last_write_time(config);
            configure_native_compiler(kind, compiler, system);
            EXPECT_EQ(fs::last_write_time(config), time);
            for (const auto& name : tools) {
                std::ifstream executable(compiler / "bin" / (".kez-real-" + name));
                const std::string original((std::istreambuf_iterator<char>(executable)), {});
                EXPECT_EQ(original, "original vendor executable\n");
            }
            const auto descriptor = compiler / "bin/.kez-compiler.conf";
            std::ifstream original_descriptor(descriptor);
            const std::string saved((std::istreambuf_iterator<char>(original_descriptor)), {});
            configure_native_compiler(kind, compiler, system, directory / "another-runtime");
            std::ifstream current_descriptor(descriptor);
            EXPECT_EQ(std::string((std::istreambuf_iterator<char>(current_descriptor)), {}), saved);
            EXPECT_EQ(fs::last_write_time(config), time);
            std::ofstream(config, std::ios::app) << "# Begin Kez native compiler runtime\n";
            EXPECT_EXIT(configure_native_compiler(kind, compiler, system),
                        testing::ExitedWithCode(EXIT_FAILURE),
                        "Malformed Kez native runtime block");
        }
        EXPECT_EXIT(configure_native_compiler("unknown", directory, system),
                    testing::ExitedWithCode(EXIT_FAILURE), "Unsupported native compiler kind");
        EXPECT_EXIT(configure_native_compiler("clang", directory, system),
                    testing::ExitedWithCode(EXIT_FAILURE), "No native compiler drivers");
        fs::remove_all(directory);
    }

    TEST(Runtime, FortranModuleChecksAcceptReadableModulesAndRejectBadOrMissingInterfaces) {
        const auto directory  = runtime_directory("fortran-interface");
        const fs::path system = std::getenv("KEZ_SYSTEM");
        const auto compiler   = system / "bin/gfortran";
        std::ofstream(directory / "provider.f90")
            << "module provider\ninteger, parameter :: value = 7\nend module\n";
        const auto result =
            run_process({compiler.string(), "-c", (directory / "provider.f90").string(), "-o",
                         (directory / "provider.o").string()},
                        false, directory);
        ASSERT_EQ(result.status, 0) << result.output;
        check_fortran_modules(compiler, {directory / "provider.mod"});
        const auto driver = directory / "dispatch-driver";
        std::ofstream(driver) << "#!/bin/sh\ncase \"$0\" in */mpifort) ;; *) exit 42 ;; esac\nexec "
                              << shell_single_quote(compiler.string()) << " \"$@\"\n";
        fs::permissions(driver, fs::perms::owner_exec, fs::perm_options::add);
        fs::create_symlink("dispatch-driver", directory / "mpifort");
        EXPECT_EQ(run_compatibility_cli({"check-fortran", (directory / "mpifort").string(),
                                         "--module", (directory / "provider.mod").string()}),
                  0);
        EXPECT_FALSE(fs::exists(directory / "probe.o"));
        std::ofstream(directory / "provider.mod", std::ios::trunc) << "incompatible module\n";
        EXPECT_EXIT(check_fortran_modules(compiler, {directory / "provider.mod"}),
                    testing::ExitedWithCode(EXIT_FAILURE), "Fortran module is incompatible");
        EXPECT_EXIT(check_fortran_modules(compiler, {directory / "missing.mod"}),
                    testing::ExitedWithCode(EXIT_FAILURE), "Missing Fortran dependency module");
        EXPECT_EXIT(check_fortran_modules(compiler, {directory / "bad-name.mod"}),
                    testing::ExitedWithCode(EXIT_FAILURE), "Invalid Fortran module path");
        EXPECT_EXIT(run_compatibility_cli({"check-fortran", compiler.string(), "--module"}),
                    testing::ExitedWithCode(EXIT_FAILURE), "requires a compiler");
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
        configure_native_compiler("clang", compiler, system);
        std::ifstream input(compiler / "bin/flang.cfg");
        const std::string wrapper((std::istreambuf_iterator<char>(input)), {});
        std::ifstream descriptor(compiler / "bin/.kez-compiler.conf");
        const std::string metadata((std::istreambuf_iterator<char>(descriptor)), {});
        EXPECT_NE(metadata.find("library=lib/native-target"), std::string::npos);
        EXPECT_EQ(metadata.find("foreign-target"), std::string::npos);
        EXPECT_EQ(wrapper.find(foreign.string()), std::string::npos);
        EXPECT_NE(wrapper.find("--gcc-toolchain=<CFGDIR>/"), std::string::npos);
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
