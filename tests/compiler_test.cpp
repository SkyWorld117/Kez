#include <elf.h>

#include <runtime/compatibility.hpp>
#include <runtime/compiler.hpp>
#include <runtime/compiler_wrapper.hpp>
#include <runtime/native_compiler.hpp>
#include <set>
#include <utils/bash_utils.hpp>
#include <utils/string_utils.hpp>

#include "runtime_fixture.hpp"

namespace runtime_tests {
    struct Compiler : RuntimeFixture {
        CompilerEnvironment selection;
        fs::path cuda, mpi;
        const std::string source = R"CPP(
#include <gnu/libc-version.h>
#include <cstdio>
#include <cstring>
            int main() {
                char headers[32];
                std::snprintf(headers, sizeof(headers), "%d.%d", __GLIBC__, __GLIBC_MINOR__);
                return std::strcmp(headers, gnu_get_libc_version());
            }
        )CPP";

        void SetUp() override {
            RuntimeFixture::SetUp();
            selection.system = selection.compiler = selection.cxx_runtime = system;
            compiler_environment_values(selection);
        }

        ProcessResult command(std::vector<std::string> arguments) {
            const auto values                    = compiler_environment_values(selection);
            std::vector<std::string> environment = {"/usr/bin/env", "CUDACXX=", "CUDA_HOME="};
            for (const auto& value : values)
                environment.push_back(value.first + '=' + value.second);
            if (!mpi.empty()) {
                for (const auto& value : mpi_environment_values(mpi))
                    environment.push_back(value.first + '=' + value.second);
            }
            if (!cuda.empty())
                for (const auto& value : vendor_environment_values(cuda))
                    environment.push_back(value.first + '=' + value.second);
            environment.insert(environment.end(), arguments.begin(), arguments.end());
            return run_process(environment);
        }

        ProcessResult driver(const std::string& name, const std::vector<std::string>& arguments) {
            const auto values                   = compiler_environment_values(selection);
            const auto key                      = name == "gcc" || name == "cc"        ? "CC"
                                                  : name == "fc" || name == "gfortran" ? "FC"
                                                                                       : "CXX";
            std::vector<std::string> invocation = {values.at(key)};
            invocation.insert(invocation.end(), arguments.begin(), arguments.end());
            return command(invocation);
        }

        /** @brief Invoke a vendor driver directly without shell compiler activation. */
        ProcessResult native_driver(const fs::path& program,
                                    const std::vector<std::string>& arguments) {
            std::vector<std::string> invocation = {"/usr/bin/env",    "-u",
                                                   "GCC_EXEC_PREFIX", "-u",
                                                   "COMPILER_PATH",   "-u",
                                                   "LIBRARY_PATH",    "-u",
                                                   "NVLOCALRC",       "-u",
                                                   "ICXCFG",          "-u",
                                                   "ICPXCFG",         "-u",
                                                   "IFXCFG",          "-u",
                                                   "KEZ_CXX_RUNTIME", "PATH=/usr/bin:/bin",
                                                   program.string()};
            invocation.insert(invocation.end(), arguments.begin(), arguments.end());
            return run_process(invocation);
        }

        /** @brief Installed compiler families used for optional cluster integration coverage. */
        std::vector<std::pair<fs::path, std::string>> installed_compilers() {
            std::vector<std::pair<fs::path, std::string>> result = {{system, "gnu"}};
            const auto compilers = system.parent_path() / "compilers";
            if (fs::is_directory(compilers))
                for (const auto& entry : fs::directory_iterator(compilers)) {
                    for (const auto& pair : std::map<std::string, std::string> {
                             {"gcc", "gnu"}, {"llvm", "clang"}, {"aocc", "clang"}}) {
                        const auto candidate = entry.path() / pair.first;
                        const auto tools     = native_compiler_drivers(pair.second);
                        if (fs::is_regular_file(candidate / "bin" / tools.front()))
                            result.emplace_back(candidate, pair.second);
                    }
                }
            const auto vendors = system.parent_path() / "vendors";
            if (fs::is_directory(vendors))
                for (const auto& entry : fs::directory_iterator(vendors)) {
                    const auto intel = entry.path() / "compiler/latest";
                    if (fs::is_regular_file(intel / "bin/icx")) result.emplace_back(intel, "intel");
                    for (const auto arch : {"Linux_x86_64", "Linux_aarch64"}) {
                        const auto platform = entry.path() / arch;
                        if (!fs::is_directory(platform)) continue;
                        for (const auto& version : fs::directory_iterator(platform)) {
                            const auto compiler = version.path() / "compilers";
                            if (fs::is_regular_file(compiler / "bin/nvc"))
                                result.emplace_back(compiler, "nvhpc");
                        }
                    }
                }
            std::set<fs::path> seen;
            std::vector<std::pair<fs::path, std::string>> unique;
            for (const auto& [compiler, kind] : result) {
                const auto prefix = fs::canonical(compiler);
                if (seen.insert(prefix).second) unique.emplace_back(prefix, kind);
            }
            return unique;
        }

        /** @brief Discover standalone CUDA installations, tolerating an empty stack. */
        std::vector<fs::path> installed_cuda() {
            std::vector<fs::path> result;
            const auto vendors = system.parent_path() / "vendors";
            if (!fs::is_directory(vendors)) return result;
            for (const auto& entry : fs::directory_iterator(vendors))
                if (entry.path().filename().string().rfind("cuda-", 0) == 0 &&
                    fs::is_regular_file(entry.path() / "bin/nvcc"))
                    result.push_back(entry.path());
            std::sort(result.begin(), result.end());
            return result;
        }

        /** @brief Own the GNU drivers/specs while reusing read-only bootstrap resources. */
        void native_system_copy(const fs::path& base, const fs::path& shared_system = {}) {
            if (fs::exists(base / "bin/gcc")) return;
            fs::create_directories(base / "bin");
            fs::create_directories(base / "lib");
            for (const auto name : {"lib64", "libexec", "include"})
                fs::create_directory_symlink(system / name, base / name);
            for (const auto& file : fs::directory_iterator(system / "bin")) {
                const auto name = file.path().filename();
                if (name == ".kez-compiler.conf") continue;
                if (name.string().size() >= 5 &&
                    name.string().substr(name.string().size() - 5) == ".lock")
                    continue;
                if (name == "gcc" || name == "g++" || name == "gfortran" ||
                    name.string().rfind(".kez-real-", 0) == 0)
                    fs::copy_file(file.path(), base / "bin" / name);
                else if (fs::is_symlink(file.path()) &&
                         !fs::read_symlink(file.path()).is_absolute())
                    fs::create_symlink(fs::read_symlink(file.path()), base / "bin" / name);
                else
                    fs::create_symlink(file.path(), base / "bin" / name);
            }
            for (const auto& file : fs::directory_iterator(system / "lib"))
                if (file.path().filename() != "kez" && file.path().filename() != "gcc")
                    fs::create_symlink(file.path(), base / "lib" / file.path().filename());
            auto query = run_process({(system / "bin/gcc").string(), "-print-file-name=specs"});
            ASSERT_EQ(query.status, 0) << query.output;
            const auto specs  = fs::canonical(trim(query.output));
            const auto target = base / specs.lexically_relative(system);
            fs::create_directories(target.parent_path());
            for (const auto& file : fs::directory_iterator(specs.parent_path())) {
                if (file.path().filename() == "specs.lock") continue;
                const auto destination = target.parent_path() / file.path().filename();
                if (file.path().filename() == "specs")
                    fs::copy_file(file.path(), destination);
                else
                    fs::create_symlink(file.path(), destination);
            }
            install_compiler_wrappers("gnu", base, shared_system.empty() ? base : shared_system,
                                      base);
        }

        /** @brief Configure owned NVCC copies while keeping installed SDKs read-only in tests. */
        void native_cuda_copy(fs::path original) {
            const auto base = directory / "native-system";
            native_system_copy(base);
            cuda = directory / original.filename();
            fs::create_directories(cuda / "bin");
            for (const auto& entry : fs::directory_iterator(original)) {
                if (entry.path().filename() == "bin") continue;
                fs::create_symlink(entry.path(), cuda / entry.path().filename());
            }
            for (const auto& entry : fs::directory_iterator(original / "bin")) {
                const auto name = entry.path().filename();
                if (name == "nvcc.profile.lock" || name == ".kez-compiler.lock" ||
                    name == ".kez-compiler.conf")
                    continue;
                if (name == "nvcc" || name == "nvcc.profile" || name == ".kez-real-nvcc")
                    fs::copy_file(entry.path(), cuda / "bin" / name);
                else
                    fs::create_symlink(entry.path(), cuda / "bin" / name);
            }
            configure_native_cuda(cuda, base);
        }

        void cmake_project(bool use_cuda) {
            put(directory / "project/main.cpp", source);
            put(directory / "project/helper.cpp", "int helper() { return 0; }\n");
            auto contents = source;
            contents += "\n";
            // Keep a real dependency on an independently installed project DSO.
            const auto return_at = contents.find("return std::strcmp");
            contents.insert(return_at, "extern int helper(); if (helper()) return 1; ");
            if (use_cuda) {
                contents.insert(0, "#include <cuda_runtime.h>\n");
                contents.insert(contents.find("return std::strcmp"),
                                "if (!cudaGetErrorString(cudaSuccess)) return 2; ");
            }
            put(directory / "project/main.cpp", contents);
            put(directory / "project/main.cu", contents);
            put(directory / "project/CMakeLists.txt", R"CMAKE(
cmake_minimum_required(VERSION 3.18)
project(automatic_runtime LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
find_package(ZLIB REQUIRED)
add_library(helper SHARED helper.cpp)
option(WITH_CUDA "Compile CUDA host code" OFF)
if(WITH_CUDA)
  enable_language(CUDA)
  find_package(CUDAToolkit REQUIRED)
  add_executable(probe main.cu)
  set_target_properties(probe PROPERTIES CUDA_STANDARD 17 CUDA_ARCHITECTURES 80)
  target_link_libraries(probe PRIVATE CUDA::cudart)
else()
  add_executable(probe main.cpp)
endif()
target_link_libraries(probe PRIVATE helper ZLIB::ZLIB)
install(TARGETS probe helper RUNTIME DESTINATION bin LIBRARY DESTINATION lib)
)CMAKE");
            auto result =
                command({(system / "bin/cmake").string(), "-S", (directory / "project").string(),
                         "-B", (directory / "build").string(), "-G", "Ninja",
                         "-DCMAKE_PREFIX_PATH=" + system.string(),
                         use_cuda ? "-DWITH_CUDA=ON" : "-DWITH_CUDA=OFF"});
            ASSERT_EQ(result.status, 0) << result.output;
            result = command({(system / "bin/cmake").string(), "--build",
                              (directory / "build").string(), "--parallel", "2"});
            ASSERT_EQ(result.status, 0) << result.output;
            EXPECT_EQ(execute(directory / "build/probe").status, 0);
            result = command({(system / "bin/cmake").string(), "--install",
                              (directory / "build").string(), "--prefix",
                              (directory / "installed").string()});
            ASSERT_EQ(result.status, 0) << result.output;
            fs::remove_all(directory / "build");
            result = execute(directory / "installed/bin/probe");
            EXPECT_EQ(result.status, 0) << result.output;
            const auto info = read_runtime_elf(directory / "installed/bin/probe");
            EXPECT_TRUE(info.no_default_lib);
            EXPECT_EQ(fs::canonical(info.interpreter), runtime_loader(system));
        }
    };

    TEST_F(Compiler, ExposesInstalledDriversWithoutSeparateProxyPaths) {
        const auto values = compiler_environment_values(selection);
        EXPECT_EQ(values.at("CC"), (system / "bin/gcc").string());
        EXPECT_EQ(values.at("CXX"), (system / "bin/g++").string());
        EXPECT_EQ(values.at("FC"), (system / "bin/gfortran").string());
        EXPECT_FALSE(values.count("KEZ_CC"));
        EXPECT_FALSE(values.count("KEZ_COMPILER_WRAPPERS"));
        for (const auto name : {"gcc", "g++", "gfortran"}) {
            const auto result = driver(name, {"--version"});
            EXPECT_EQ(result.status, 0) << result.output;
        }
    }

    TEST_F(Compiler, CompilerEnvironmentDefaultsToItsExplicitSystem) {
        const auto base = directory / "alternate-system";
        native_system_copy(base);
        const auto result = execute(helper, {"compiler-env", "--system", base.string()});
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_NE(
            result.output.find("export CC=" + shell_single_quote((base / "bin/gcc").string())),
            std::string::npos)
            << result.output;
        EXPECT_NE(result.output.find("export KEZ_SYSTEM=" + shell_single_quote(base.string())),
                  std::string::npos)
            << result.output;
    }

    TEST_F(Compiler, AllInstalledFamiliesCompileAndRunThroughInstalledDriverPaths) {
        put(directory / "native.c", "#include <gnu/libc-version.h>\n#include <stdio.h>\n"
                                    "int main(void) { puts(gnu_get_libc_version()); return 0; }\n");
        put(directory / "native.cpp", source);
        put(directory / "native-omp.cpp", "#include <omp.h>\nint main() { int count=0;\n"
                                          "#pragma omp parallel reduction(+:count)\n"
                                          "count += 1;\nreturn count == 2 ? 0 : 1; }\n");
        put(directory / "native.f90",
            "program main\nuse iso_c_binding\nimplicit none\n"
            "interface\nfunction version() bind(C,name='gnu_get_libc_version') result(p)\n"
            "import c_ptr\ntype(c_ptr) :: p\nend function\nend interface\n"
            "if (.not. c_associated(version())) stop 1\nend program\n");
        for (const auto& [compiler, kind] : installed_compilers()) {
            const auto tools = native_compiler_drivers(kind);
            for (unsigned language = 0; language < tools.size(); ++language) {
                const auto program = compiler / "bin" / tools[language];
                if (!fs::is_regular_file(program)) continue;
                SCOPED_TRACE(program.string());
                const auto output = directory / "native-probe";
                const auto input  = directory / (language == 0   ? "native.c"
                                                 : language == 1 ? "native.cpp"
                                                                 : "native.f90");
                const auto invoke = [&](const std::vector<std::string>& args) {
                    return native_driver(program, args);
                };
                auto result = invoke({input.string(), "-o", output.string()});
                ASSERT_EQ(result.status, 0) << result.output;
                EXPECT_EQ(execute(output).status, 0);
                const auto info = read_runtime_elf(output);
                EXPECT_TRUE(info.no_default_lib);
                EXPECT_EQ(fs::canonical(info.interpreter), runtime_loader(system));
                result = invoke({"-c", input.string(), "-o", (directory / "native.o").string()});
                EXPECT_EQ(result.status, 0) << result.output;
                EXPECT_FALSE(read_runtime_elf(directory / "native.o").dynamic);
                if (language == 0 && kind != "nvhpc") {
                    result = invoke({input.string(), kind == "gnu" ? "-static-pie" : "-static",
                                     "-o", output.string()});
                    ASSERT_EQ(result.status, 0) << result.output;
                    EXPECT_TRUE(read_runtime_elf(output).interpreter.empty());
                    EXPECT_EQ(execute(output).status, 0);
                }
                if (language == 1) {
                    const auto openmp = kind == "intel"   ? "-qopenmp"
                                        : kind == "nvhpc" ? "-mp"
                                                          : "-fopenmp";
                    result            = invoke(
                        {(directory / "native-omp.cpp").string(), openmp, "-o", output.string()});
                    ASSERT_EQ(result.status, 0) << result.output;
                    EXPECT_EQ(
                        execute("/usr/bin/env", {"OMP_NUM_THREADS=2", output.string()}).status, 0);
                }
            }
        }
    }

    TEST_F(Compiler, ConcurrentBuildsSelectDifferentGnuRuntimesWithoutSharedWrites) {
        fs::path alternate;
        auto compilers    = installed_compilers();
        const auto suites = compilers;
        for (const auto& [compiler, kind] : suites)
            if (kind == "nvhpc" && fs::is_regular_file(compiler / "bin/nvcc"))
                compilers.emplace_back(compiler, "cuda-shim");
        for (const auto& [compiler, kind] : compilers)
            if (kind == "gnu" && compiler != system) alternate = compiler;
        if (alternate.empty()) GTEST_SKIP() << "A second installed GCC is required";
        for (const auto& vendor : installed_cuda()) compilers.emplace_back(vendor, "cuda");
        put(directory / "runtime.cpp",
            "#include <string>\n#include <stdexcept>\n"
            "int main() { try { throw std::runtime_error(\"Kez\"); } "
            "catch (...) { return std::string(100, 'K').size()!=100; } }\n");
        fs::copy_file(directory / "runtime.cpp", directory / "runtime.cu");
        for (const auto& [compiler, kind] : compilers) {
            SCOPED_TRACE(compiler.string());
            const bool cuda_driver = kind.rfind("cuda", 0) == 0;
            // Compile-time runtime choices must not write specs, profiles, cfgs
            // or the installation descriptor, even when builds overlap.
            std::map<fs::path, std::pair<std::string, fs::file_time_type>> files;
            for (const auto& entry : fs::directory_iterator(compiler / "bin")) {
                const auto path = entry.path();
                if (path.extension() == ".cfg" || path.filename() == "siterc" ||
                    path.filename() == "nvcc.profile" || path.filename() == ".kez-compiler.conf")
                    files[path] = {read_file(path.string()), fs::last_write_time(path)};
            }
            const auto program =
                compiler / "bin" / (cuda_driver ? "nvcc" : native_compiler_drivers(kind)[1]);
            if (kind == "gnu") {
                const auto query = native_driver(program, {"-print-file-name=specs"});
                ASSERT_EQ(query.status, 0) << query.output;
                const fs::path path = trim(query.output);
                files[path]         = {read_file(path.string()), fs::last_write_time(path)};
            }
            const auto result =
                run_process({"/bin/bash", "-c", R"SH(
set -eu
env KEZ_CXX_RUNTIME="$4" "$1" --kez-gcc-runtime="$4" "$2" -o "$3/first" >"$3/first.log" 2>&1 &
first=$!
env KEZ_CXX_RUNTIME="$4" "$1" --kez-gcc-runtime "$5" "$2" -o "$3/second" >"$3/second.log" 2>&1 &
second=$!
wait "$first" || { cat "$3/first.log"; exit 1; }
wait "$second" || { cat "$3/second.log"; exit 1; }
"$3/first"
"$3/second"
"$6" --list "$3/first"
"$6" --list "$3/second"
)SH",
                             "concurrent-runtimes", program.string(),
                             (directory / (cuda_driver ? "runtime.cu" : "runtime.cpp")).string(),
                             directory.string(), system.string(), alternate.string(),
                             runtime_loader(system).string()});
            ASSERT_EQ(result.status, 0) << result.output;
            for (const auto& runtime : {system, alternate})
                for (const auto name : {"libstdc++.so.6", "libgcc_s.so.1"})
                    EXPECT_NE(result.output.find((runtime / "lib64" / name).string()),
                              std::string::npos)
                        << result.output;
            for (const auto& [path, saved] : files) {
                EXPECT_EQ(read_file(path.string()), saved.first);
                EXPECT_EQ(fs::last_write_time(path), saved.second);
            }
        }
    }

    TEST_F(Compiler, RuntimeSelectionRejectsIncompleteAndForeignCompilers) {
        EXPECT_EQ(resolve_gcc_runtime("system", system), fs::canonical(system));
        EXPECT_EQ(resolve_gcc_runtime("auto", system), fs::canonical(system));
        EXPECT_EXIT(resolve_gcc_runtime("missing", system), testing::ExitedWithCode(EXIT_FAILURE),
                    "absolute prefix");
        EXPECT_EXIT(resolve_gcc_runtime(directory.string(), system),
                    testing::ExitedWithCode(EXIT_FAILURE), "installed complete compiler");
        put(directory / "bin/gcc", "#!/bin/sh\nexit 0\n", 0755);
        put(directory / "lib64/libstdc++.so.6", "foreign library");
        put(directory / "lib64/libgcc_s.so.1", "foreign library");
        EXPECT_EXIT(resolve_gcc_runtime(directory.string(), system),
                    testing::ExitedWithCode(EXIT_FAILURE), "architecture mismatch");
        const auto result = native_driver(system / "bin/gcc", {"-v"});
        EXPECT_EQ(result.status, 0) << result.output;
        put(directory / "verbose.rsp", "-v\n");
        const auto response =
            native_driver(system / "bin/gcc", {"@" + (directory / "verbose.rsp").string()});
        EXPECT_EQ(response.status, 0) << response.output;
    }

    TEST_F(Compiler, WrappedClangSupportsStaticPieWithoutChangingOtherLinkModes) {
        unsigned tested = 0;
        for (const auto& [compiler, kind] : installed_compilers()) {
            if (kind != "clang" && kind != "intel") continue;
            const auto tools = native_compiler_drivers(kind);
            for (unsigned language = 0; language < 2; ++language) {
                const auto program = compiler / "bin" / tools[language];
                if (!fs::is_regular_file(program)) continue;
                ++tested;
                SCOPED_TRACE(program.string());
                const auto input  = directory / (language == 0 ? "probe.c" : "probe.cpp");
                const auto output = directory / "probe";
                put(input, "#include <stdio.h>\nint main(void) { puts(\"OK\"); return 0; }\n");
                for (const auto& mode :
                     std::vector<std::vector<std::string>> {{},
                                                            {"-fPIE", "-pie"},
                                                            {"-fno-pie", "-no-pie"},
                                                            {"-static"},
                                                            {"-shared", "-fPIC"}}) {
                    SCOPED_TRACE(join(mode, " "));
                    auto args = mode;
                    args.insert(args.end(), {input.string(), "-o", output.string()});
                    const auto result = native_driver(program, args);
                    ASSERT_EQ(result.status, 0) << result.output;
                    if (mode.empty() || mode.front() != "-shared") {
                        EXPECT_EQ(execute(output).status, 0);
                    }
                    fs::remove(output);
                }
                put(directory / "static-pie.rsp", "-static-pie\n");
                for (const auto& option :
                     {std::string("-static-pie"), "@" + (directory / "static-pie.rsp").string()}) {
                    SCOPED_TRACE(option);
                    const auto result = native_driver(
                        program, {"-fPIE", option, input.string(), "-o", output.string()});
                    ASSERT_EQ(result.status, 0) << result.output;
                    const auto info = read_runtime_elf(output);
                    EXPECT_TRUE(info.interpreter.empty());
                    EXPECT_TRUE(info.rpath.empty());
                    EXPECT_EQ(execute(output).status, 0);
                }
            }
        }
        if (!tested) GTEST_SKIP() << "No installed Clang-family compiler";
    }

    TEST_F(Compiler, NativeNvhpcConditionsRuntimeDefaultsOnTheFinalLinkMode) {
        put(directory / "probe.c", "#include <stdio.h>\n"
                                   "int main(void) { puts(\"OK\"); return 0; }\n");
        put(directory / "probe.cpp", "#include <string>\nint main() { "
                                     "std::string text(100, 'K'); return text.size() != 100; }\n");
        put(directory / "probe.f90", "program main\nprint *, 'OK'\nend program\n");
        unsigned tested = 0;
        for (const auto& [compiler, kind] : installed_compilers()) {
            if (kind != "nvhpc") continue;
            const auto tools = native_compiler_drivers(kind);
            for (unsigned language = 0; language < tools.size(); ++language) {
                const auto program = compiler / "bin" / tools[language];
                if (!fs::is_regular_file(program)) continue;
                ++tested;
                SCOPED_TRACE(program.string());
                const auto input  = directory / (language == 0   ? "probe.c"
                                                 : language == 1 ? "probe.cpp"
                                                                 : "probe.f90");
                const auto output = directory / "probe";
                for (const auto& mode : std::vector<std::vector<std::string>> {{},
                                                                               {"-fPIE"},
                                                                               {"-shared", "-fPIC"},
                                                                               {"-static-nvidia"},
                                                                               {"-Bstatic-nvidia"},
                                                                               {"-static"},
                                                                               {"-Bstatic"},
                                                                               {"-r"}}) {
                    SCOPED_TRACE(join(mode, " "));
                    const bool shared  = !mode.empty() && mode.front() == "-shared";
                    const bool partial = !mode.empty() && mode.front() == "-r";
                    const bool dynamic = mode.empty() || (mode.front() != "-static" &&
                                                          mode.front() != "-Bstatic" && !partial);
                    auto args          = mode;
                    args.insert(args.end(), {input.string(), "-o", output.string()});
                    auto result = native_driver(program, args);
                    ASSERT_EQ(result.status, 0) << result.output;
                    const auto info = read_runtime_elf(output);
                    EXPECT_TRUE(info.elf);
                    EXPECT_EQ(info.dynamic, dynamic);
                    EXPECT_EQ(info.no_default_lib, dynamic);
                    if (dynamic) {
                        EXPECT_NE(info.rpath.find("$ORIGIN"), std::string::npos);
                        EXPECT_NE(info.rpath.find("system/lib"), std::string::npos);
                        if (!shared) {
                            EXPECT_EQ(fs::canonical(info.interpreter), runtime_loader(system));
                        }
                    } else {
                        EXPECT_TRUE(info.interpreter.empty());
                        EXPECT_TRUE(info.rpath.empty());
                    }
                    if (partial) {
                        EXPECT_EQ(info.type, ET_REL);
                    }
                    if (!mode.empty() && mode.front() == "-fPIE") {
                        EXPECT_EQ(info.type, ET_DYN);
                    }
                    if (!shared && !partial) {
                        EXPECT_EQ(execute(output).status, 0);
                    }
                    // Static linkers can silently ignore dynamic flags. Check
                    // the actual command as well as the resulting ELF metadata.
                    args.push_back("-dryrun");
                    result = native_driver(program, args);
                    ASSERT_EQ(result.status, 0) << result.output;
                    EXPECT_EQ(result.output.find("nodefaultlib") != std::string::npos, dynamic)
                        << result.output;
                }
            }
        }
        if (!tested) GTEST_SKIP() << "No installed NVHPC compiler";
    }

    TEST_F(Compiler, NativeVendorAndClangDriversSupportCmakeBuildAndInstallation) {
        for (const auto& [compiler, kind] : installed_compilers()) {
            if (kind == "gnu") continue;
            SCOPED_TRACE(compiler.string());
            selection.compiler = compiler;
            selection.kind     = kind;
            cmake_project(false);
            fs::remove_all(directory / "installed");
        }
    }

    TEST_F(Compiler, ModulefilesHonorConfiguredCompilerStorage) {
        const auto work     = directory / "work";
        const auto base     = work / "env/system";
        const auto compiler = work / "custom-tools/gcc-local";
        native_system_copy(base);
        native_system_copy(compiler, base);
        const auto home = work / "checkout";
        fs::create_directories(home);
        fs::create_directory_symlink(fs::path(KEZ_SOURCE_DIR) / "bin", home / "bin");
        auto manifest = YAML::LoadFile((fs::path(KEZ_SOURCE_DIR) / "manifest.yaml").string());
        manifest["paths"]["compilers"] = "custom-tools";
        put(home / "manifest.yaml", YAML::Dump(manifest));
        fs::copy_file(fs::path(std::getenv("KEZ_WORKDIR")) / "config.yaml", work / "config.yaml");
        const auto result = run_process(
            {"/usr/bin/env", "KEZ_HOME=" + home.string(), "KEZ_WORKDIR=" + work.string(),
             "KEZ_SYSTEM=" + base.string(), "KEZ_ENV=" + (work / "env").string(), "/bin/bash",
             (fs::path(KEZ_SOURCE_DIR) / "scripts/gen_modulefile.sh").string(), compiler.string()});
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_NE(result.output.find("setenv CXX \"" + (compiler / "bin/g++").string() + "\""),
                  std::string::npos)
            << result.output;
    }

    TEST_F(Compiler, ShellDefaultsSwitchAndRestoreTogetherAndModulefilesUseTheSameDrivers) {
        const auto work = directory / "work";
        native_system_copy(work / "env/system");
        native_system_copy(work / "env/compilers/gcc-local", work / "env/system");
        put(directory / "main.cpp", source);
        const auto result = run_process(
            {"/usr/bin/env", "-u", "KEZ_COMPILER", "-u", "KEZ_VENDOR",
             "KEZ_WORKDIR=" + work.string(), "CUDA_HOME=", "CUDAToolkit_ROOT=", "/bin/bash",
             "--noprofile", "--norc", "-c", R"SH(
set -Eeuo pipefail
unset CC CXX FC CUDACXX CUDAHOSTCXX
export OMPI_CC=site-cc OMPI_CXX=site-cxx OMPI_FC=site-fc
source "$1/setup-env.sh"
[[ -x $CC && -x $CXX && -x $FC && $(command -v g++) == "$CXX" ]]
[[ $OMPI_CC == site-cc && $OMPI_CXX == site-cxx && $OMPI_FC == site-fc ]]
[[ :$CMAKE_PREFIX_PATH: == *:"$KEZ_WORKDIR/env/system":* ]]
baseline=$CXX
raw_baseline=$CXX
baseline_path=$PATH
source "$1/setup-env.sh"
[[ $CXX == "$baseline" && $PATH == "$baseline_path" ]]
"$CXX" "$2" -o "$3"
"$3"
kez compiler load gcc-local --gcc-runtime system
[[ $KEZ_COMPILER == gcc-local && $CXX != "$raw_baseline" && $CXX != "$baseline" && $(command -v g++) == "$CXX" ]]
[[ $KEZ_CXX_RUNTIME == "$KEZ_SYSTEM" ]]
[[ $OMPI_CXX == site-cxx ]]
source "$1/setup-env.sh"
[[ $KEZ_COMPILER == gcc-local ]]
bash "$1/scripts/gen_modulefile.sh" "$KEZ_WORKDIR/env/compilers/gcc-local" > "$4"
rg -F "setenv CXX \"$CXX\"" "$4"
rg -F 'prepend-path CMAKE_PREFIX_PATH ' "$4"
kez compiler unload
[[ $CXX == "$baseline" && $CXX == "$raw_baseline" && $PATH == "$baseline_path" && ! ${KEZ_COMPILER+x} ]]
[[ $OMPI_CXX == site-cxx ]]
[[ ! ${CUDACXX+x} && ! ${CUDAHOSTCXX+x} ]]
yq -i '.settings.default_compiler = "gcc@local"' "$KEZ_WORKDIR/config.yaml"
source "$1/setup-env.sh"
[[ $KEZ_COMPILER == gcc-local && $CXX != "$raw_baseline" ]]
kez compiler unload
[[ $CXX == "$baseline" ]]
export CC=custom-cc CXX=custom-cxx FC=custom-fc
unset CMAKE_PREFIX_PATH PKG_CONFIG_PATH
source "$1/setup-env.sh"
[[ $KEZ_COMPILER == gcc-local ]]
[[ $CC == "$KEZ_WORKDIR/env/compilers/gcc-local/bin/gcc" ]]
[[ $CXX == "$KEZ_WORKDIR/env/compilers/gcc-local/bin/g++" ]]
[[ $FC == "$KEZ_WORKDIR/env/compilers/gcc-local/bin/gfortran" ]]
[[ :$CMAKE_PREFIX_PATH: == *:"$KEZ_SYSTEM":* ]]
[[ :$PKG_CONFIG_PATH: == *:"$KEZ_SYSTEM/lib/pkgconfig":* ]]
)SH",
             "compiler-shell-test", KEZ_SOURCE_DIR, (directory / "main.cpp").string(),
             (directory / "program").string(), (directory / "modulefile").string()});
        EXPECT_EQ(result.status, 0) << result.output;
    }

    TEST_F(Compiler, PreservesTheRawCompilerExecutableAlias) {
        selection.compiler = directory / "compiler";
        put(selection.compiler / "bin/real-driver", "#!/bin/sh\nprintf '%s\\n' \"${0##*/}\"\n",
            0755);
        fs::create_symlink("real-driver", selection.compiler / "bin/g++");
        const auto result = driver("c++", {"--version"});
        EXPECT_EQ(result.status, 0) << result.output;
        EXPECT_EQ(result.output, "g++\n");
    }

    TEST_F(Compiler, VendorAndCompilerSelectionsAreIndependent) {
        const auto work = directory / "work";
        fs::create_directories(work / "env/compilers/gcc-local");
        native_system_copy(work / "env/system");
        native_system_copy(work / "env/compilers/gcc-local", work / "env/system");
        for (const auto name : {"cuda-one", "cuda-two"}) {
            put(work / "env/vendors" / name / "bin/nvcc",
                "#!/bin/sh\nprintf '%s\\n' " + std::string(name) + "\n", 0755);
            put(work / "env/vendors" / name / "bin/nvcc.profile", "# vendor settings\n");
        }
        fs::create_directories(work / "env/vendors/other-sdk/bin");
        put(work / "env/vendors/cuda-broken/bin/nvcc", "#!/bin/sh\nexit 0\n", 0755);
        const auto result = run_process(
            {"/usr/bin/env", "-u", "KEZ_COMPILER", "-u", "KEZ_VENDOR",
             "KEZ_WORKDIR=" + work.string(), "/bin/bash", "--noprofile", "--norc", "-c", R"SH(
set -Eeuo pipefail
unset KEZ_VENDOR_PREFIX CUDA_HOME CUDAToolkit_ROOT CUDACXX CUDAHOSTCXX
source "$1/setup-env.sh"
compiler=$CXX
raw_compiler=$CXX
[[ ! ${CUDACXX+x} ]]
[[ ! -e $KEZ_HOME/bin/keznvcc ]]
kez vendor load cuda-one
cuda_compiler=$CUDACXX
[[ $CXX == "$compiler" && $CXX == "$raw_compiler" && $CUDACXX == "$KEZ_WORKDIR/env/vendors/cuda-one/bin/nvcc" ]]
[[ $(command -v nvcc) == "$CUDACXX" ]]
[[ $("$CUDACXX" --version) == cuda-one ]]
if kez vendor load cuda-two; then exit 41; fi
kez compiler load gcc-local
[[ $CUDACXX == "$cuda_compiler" && $("$CUDACXX" --version) == cuda-one ]]
[[ $(command -v nvcc) == "$CUDACXX" ]]
selected=$CXX
source "$1/setup-env.sh"
[[ $CXX == "$selected" && $("$CUDACXX" --version) == cuda-one ]]
kez vendor unload
[[ $CXX == "$selected" && ! ${CUDA_HOME+x} && ! ${CUDACXX+x} ]]
kez vendor load cuda-two
[[ $CUDACXX != "$cuda_compiler" && $CUDACXX == "$KEZ_WORKDIR/env/vendors/cuda-two/bin/nvcc" && $("$CUDACXX" --version) == cuda-two ]]
kez compiler unload
[[ $CXX == "$raw_compiler" && $("$CUDACXX" --version) == cuda-two ]]
bash "$1/scripts/gen_modulefile.sh" "$KEZ_WORKDIR/env/vendors/cuda-two" > "$2"
rg -F "setenv CUDACXX \"$CUDACXX\"" "$2"
rg -x 'unsetenv CUDAHOSTCXX' "$2"
if rg -q '^setenv (CC|CXX|KEZ_CC|KEZ_CXX) ' "$2"; then exit 42; fi
kez vendor unload
kez vendor load other-sdk
[[ $KEZ_VENDOR == other-sdk && ! ${CUDACXX+x} && $CXX == "$raw_compiler" ]]
kez vendor unload
[[ ! ${KEZ_VENDOR+x} ]]
before_failed_load=$PATH
if kez vendor load cuda-broken; then exit 43; fi
[[ ! ${KEZ_VENDOR+x} && ! ${KEZ_VENDOR_PREFIX+x} && ! ${CUDACXX+x} && $PATH == "$before_failed_load" ]]
)SH",
             "independent-load-test", KEZ_SOURCE_DIR, (directory / "modulefile").string()});
        EXPECT_EQ(result.status, 0) << result.output;
        EXPECT_FALSE(fs::exists(work / ".toolchains"));
    }

    TEST_F(Compiler, NativeDefaultsApplyWithoutOutputPostprocessing) {
        const auto output = directory / "program";
        compile("int main(void) { return 0; }\n", directory / "unrelated");
        const auto unrelated = read_file(directory / "unrelated");
        put(directory / "main.cpp", source);
        const auto result =
            driver("c++", {(directory / "main.cpp").string(), "-o", output.string()});
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_EQ(execute(output).status, 0);
        EXPECT_EQ(read_file(directory / "unrelated"), unrelated);
        const auto info = read_runtime_elf(output);
        EXPECT_TRUE(info.no_default_lib);
        EXPECT_NE(info.rpath.find("$ORIGIN/../lib"), std::string::npos);
        EXPECT_EQ(fs::canonical(info.interpreter), runtime_loader(system));
    }

    TEST_F(Compiler, SupportsResponseFilesAndPathsContainingSpaces) {
        const auto output = directory / "output with spaces";
        put(directory / "main.cpp", source);
        put(directory / "link.rsp",
            "\"" + (directory / "main.cpp").string() + "\" -o \"" + output.string() + "\"\n");
        const auto result = driver("g++", {"@" + (directory / "link.rsp").string()});
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_TRUE(read_runtime_elf(output).no_default_lib);
        EXPECT_EQ(execute(output).status, 0);
    }

    TEST_F(Compiler, CompileOnlyDoesNotTouchAnExistingExecutable) {
        compile("int main(void) { return 0; }\n", directory / "a.out");
        const auto original = read_file(directory / "a.out");
        put(directory / "source.c", "int helper(void) { return 0; }\n");
        const auto result = driver("gcc", {"-c", (directory / "source.c").string(), "-o",
                                           (directory / "object.o").string()});
        EXPECT_EQ(result.status, 0) << result.output;
        EXPECT_EQ(read_file(directory / "a.out"), original);
        EXPECT_FALSE(read_runtime_elf(directory / "object.o").no_default_lib);
    }

    TEST_F(Compiler, PreservesStaticPieAndCompilerFailures) {
        put(directory / "main.c", "int main(void) { return 0; }\n");
        auto result = driver("gcc", {(directory / "main.c").string(), "-static-pie", "-o",
                                     (directory / "static").string()});
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_TRUE(read_runtime_elf(directory / "static").interpreter.empty());
        EXPECT_EQ(execute(directory / "static").status, 0);
        put(directory / "broken.cpp", "this is not C++\n");
        put(directory / "previous", "previous output");
        result = driver(
            "g++", {(directory / "broken.cpp").string(), "-o", (directory / "previous").string()});
        EXPECT_NE(result.status, 0);
        EXPECT_EQ(read_file(directory / "previous"), "previous output");
    }

    TEST_F(Compiler, InstallationAuditRejectsUndeclaredHostDependencies) {
        fs::path host;
        for (const auto name : {"libcap.so.2", "libselinux.so.1", "libxml2.so.2"}) {
            if (fs::exists(fs::path("/usr/lib64") / name) && !fs::exists(system / "lib" / name)) {
                host = fs::path("/usr/lib64") / name;
                break;
            }
        }
        if (host.empty()) GTEST_SKIP();
        put(directory / "main.c", "int main(void) { return 0; }\n");
        const auto output = directory / "application/rejected";
        fs::create_directories(output.parent_path());
        const auto result =
            driver("gcc", {(directory / "main.c").string(), "-Wl,--no-as-needed", host.string(),
                           "-Wl,-rpath," + host.parent_path().string(), "-o", output.string()});
        ASSERT_EQ(result.status, 0) << result.output;
        RuntimeOptions policy;
        policy.prefix        = output.parent_path();
        policy.system        = system;
        policy.allowed_roots = {directory, system};
        const auto report    = audit_runtime(policy);
        EXPECT_TRUE(std::any_of(report.violations.begin(), report.violations.end(),
                                [&](const auto& message) {
                                    return message.find("undeclared host dependency " +
                                                        host.filename().string()) !=
                                           std::string::npos;
                                }))
            << join(report.violations, "\n");
    }

    TEST_F(Compiler, CmakeBuildAndInstallNeedNoRuntimeOptionsOrFinalization) {
        cmake_project(false);
    }

    TEST_F(Compiler, OriginalOpenMpiDriversUseNativeCompilers) {
        const auto mpis = system.parent_path() / "mpis";
        fs::path wrapper;
        std::error_code error;
        fs::recursive_directory_iterator iterator(mpis, error), end;
        for (; !error && iterator != end; iterator.increment(error)) {
            if (iterator->path().filename() == "mpicxx") {
                wrapper = iterator->path();
                break;
            }
        }
        if (wrapper.empty()) GTEST_SKIP();
        const auto vendors = system.parent_path() / "vendors";
        compiler_environment_values(selection);
        put(directory / "mpi.cpp", "#include <mpi.h>\nint main() { int initialized = 0; "
                                   "MPI_Initialized(&initialized); return initialized; }\n");
        const auto output = directory / "mpi-probe";
        mpi               = wrapper.parent_path().parent_path();
        const auto result = command({(mpi / "bin/mpicxx").string(),
                                     (directory / "mpi.cpp").string(), "-o", output.string()});
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_TRUE(read_runtime_elf(output).no_default_lib);
        EXPECT_EQ(execute(output).status, 0);
        compile("int main(void) { return 0; }\n", directory / "a.out");
        const auto previous = read_file(directory / "a.out");
        const auto query =
            command({"/bin/bash", "-c", "cd \"$1\"; exec \"$2\" --showme:command", "mpi-query",
                     directory.string(), (mpi / "bin/mpicxx").string()});
        EXPECT_EQ(query.status, 0) << query.output;
        EXPECT_EQ(read_file(directory / "a.out"), previous);
    }

    TEST_F(Compiler, MpiBindingAndModulefilesAreIndependentOfPlainCompilers) {
        const auto work       = directory / "work";
        const auto mpi_prefix = work / "env/mpis/mpi-local/openmpi";
        native_system_copy(work / "env/system");
        native_system_copy(work / "env/compilers/gcc-local", work / "env/system");
        // MPI owns its recorded compiler independently of the plain selection.
        // Its documented overrides remain available without Kez proxies.
        for (const auto& pair : std::map<std::string, std::string> {
                 {"mpicc", "gcc"}, {"mpicxx", "g++"}, {"mpifort", "gfortran"}}) {
            const auto selector = pair.first == "mpicc"    ? "OMPI_CC"
                                  : pair.first == "mpicxx" ? "OMPI_CXX"
                                                           : "OMPI_FC";
            put(mpi_prefix / "bin" / pair.first,
                "#!/bin/bash\nexec \"${" + std::string(selector) + ":-" +
                    (system / "bin" / pair.second).string() + "}\" \"$@\"\n",
                0755);
        }
        runtime_profile_identity(work / "env/mpis/mpi-local", work / "env/system",
                                 work / "env/system", true);
        put(directory / "provider.f90", "module provider\ncontains\ninteger function "
                                        "answer()\nanswer=42\nend function\nend module\n");
        put(directory / "consumer.f90",
            "program consumer\nuse provider\nif(answer()/=42)stop 1\nend program\n");
        const auto result = run_process({"/usr/bin/env", "-u", "KEZ_COMPILER", "-u", "KEZ_MPI",
                                         "-u", "KEZ_VENDOR", "KEZ_WORKDIR=" + work.string(),
                                         "/bin/bash", "--noprofile", "--norc", "-c", R"SH(
set -Eeuo pipefail
source "$1/setup-env.sh"
unset OMPI_CC OMPI_CXX OMPI_FC
plain_cxx=$CXX
plain_target=$CXX
kez mpi load mpi-local
mpi_fc=$MPIFC
mpi_target=$MPIFC
[[ $CXX == "$plain_cxx" && $CXX == "$plain_target" && $MPIFC == "$KEZ_WORKDIR/env/mpis/mpi-local/openmpi/bin/mpifort" ]]
"$MPIFC" -J"$2" -c "$2/provider.f90" -o "$2/provider.o"
kez compiler load gcc-local
[[ $CXX != "$plain_target" && $MPIFC == "$mpi_fc" && $MPIFC == "$mpi_target" ]]
export KEZ_FC=/bin/false
"$MPIFC" -I"$2" "$2/consumer.f90" "$2/provider.o" -o "$2/consumer"
"$2/consumer"
source "$1/setup-env.sh"
[[ $MPIFC == "$mpi_fc" && $MPIFC == "$mpi_target" ]]
kez compiler unload
[[ $MPIFC == "$mpi_fc" && $MPIFC == "$mpi_target" ]]
bash "$1/scripts/gen_modulefile.sh" "$KEZ_WORKDIR/env/mpis/mpi-local" > "$2/modulefile"
rg -F "setenv MPIFC \"$MPIFC\"" "$2/modulefile"
if rg -q '^setenv (CC|CXX|FC|KEZ_CC|KEZ_CXX|KEZ_FC|OMPI_) ' "$2/modulefile"; then exit 42; fi
kez compiler load gcc-local
selected=$CXX
kez mpi unload
[[ $CXX == "$selected" && ! ${MPIFC+x} && ! ${OMPI_FC+x} ]]
kez compiler unload
)SH",
                                         "mpi-isolation-test", KEZ_SOURCE_DIR, directory.string()});
        EXPECT_EQ(result.status, 0) << result.output;
    }

    TEST_F(Compiler, ClangFortranDriversBuildAndRunOpenMp) {
        const auto compilers = system.parent_path() / "compilers";
        std::error_code error;
        fs::directory_iterator iterator(compilers, error), end;
        bool tested = false;
        put(directory / "openmp.f90", R"F90(
program main
  use omp_lib
  integer :: threads = 0
!$omp parallel reduction(+:threads)
  threads = threads + 1
!$omp end parallel
  if (threads /= 2) stop 1
end program
)F90");
        for (; !error && iterator != end; iterator.increment(error)) {
            for (const auto name : {"aocc", "llvm"}) {
                const auto prefix = iterator->path() / name;
                if (!fs::is_regular_file(prefix / "bin/flang", error)) continue;
                SCOPED_TRACE(prefix.string());
                tested             = true;
                selection.kind     = "clang";
                selection.compiler = prefix;
                const auto output  = directory / "fortran";
                const auto result  = driver(
                    "fc", {"-fopenmp", (directory / "openmp.f90").string(), "-o", output.string()});
                ASSERT_EQ(result.status, 0) << result.output;
                EXPECT_EQ(execute("/usr/bin/env", {"OMP_NUM_THREADS=2", output.string()}).status,
                          0);
                EXPECT_TRUE(read_runtime_elf(output).no_default_lib);
            }
        }
        if (!tested) GTEST_SKIP();
    }

    TEST_F(Compiler, CudaHostUsesTheSelectedNewerGnuRuntimeAfterInstallation) {
        const auto compilers = system.parent_path() / "compilers";
        std::error_code error;
        fs::directory_iterator iterator(compilers, error), end;
        for (; !error && iterator != end; iterator.increment(error)) {
            const auto prefix = iterator->path() / "gcc";
            if (fs::is_regular_file(prefix / "bin/g++", error)) {
                selection.compiler = selection.cxx_runtime = prefix;
                break;
            }
        }
        if (selection.compiler == system) GTEST_SKIP();
        const auto toolkits = installed_cuda();
        if (toolkits.empty()) GTEST_SKIP();
        native_cuda_copy(toolkits.front());
        cmake_project(true);
        const auto result = execute(runtime_loader(system),
                                    {"--list", (directory / "installed/bin/probe").string()});
        EXPECT_EQ(result.status, 0) << result.output;
        EXPECT_NE(result.output.find(selection.cxx_runtime.string()), std::string::npos)
            << result.output;
    }

    TEST_F(Compiler, CudaBuildAndInstallNeedNoRuntimeOptionsOrFinalization) {
        const auto toolkits = installed_cuda();
        if (toolkits.empty()) GTEST_SKIP();
        native_cuda_copy(toolkits.front());
        compiler_environment_values(selection);
        cmake_project(true);
    }

    TEST_F(Compiler, NativeCudaProfilesCoverAbsoluteAndPathCallsWithoutActivation) {
        unsigned int tested = 0;
        for (const auto& toolkit : installed_cuda()) {
            native_cuda_copy(toolkit);
            ++tested;
            const auto profile   = cuda / "bin/nvcc.profile";
            const auto timestamp = fs::last_write_time(profile);
            const auto contents  = read_file(profile.string());
            const auto query     = run_process(
                {(directory / "native-system/bin/gcc").string(), "-print-file-name=specs"});
            ASSERT_EQ(query.status, 0) << query.output;
            const auto specs           = fs::canonical(trim(query.output));
            const auto specs_timestamp = fs::last_write_time(specs);
            configure_native_cuda(cuda, directory / "native-system");
            EXPECT_EQ(fs::last_write_time(profile), timestamp);
            EXPECT_EQ(fs::last_write_time(specs), specs_timestamp);
            EXPECT_EQ(read_file(profile.string()), contents);
            put(cuda / "main.cu",
                "#include <cuda_runtime.h>\n__global__ void kernel() {}\n" + source);
            const auto alias = cuda / "bin/nvcc-alias";
            fs::create_symlink(cuda / "bin/nvcc", alias);
            const auto external_alias = directory / (cuda.filename().string() + "-nvcc");
            fs::create_symlink(cuda / "bin/nvcc", external_alias);
            put(cuda / "upstream-wrapper",
                "#!/bin/sh\nexec \"" + (cuda / "bin/nvcc").string() + "\" -ccbin g++ \"$@\"\n",
                0755);
            for (const auto& compiler :
                 {cuda / "bin/nvcc", alias, external_alias, cuda / "upstream-wrapper"}) {
                const auto executable = cuda / "probe";
                const auto result     = run_process({"/usr/bin/env",
                                                     "-u",
                                                     "KEZ_CXX_RUNTIME",
                                                     "-u",
                                                     "GCC_EXEC_PREFIX",
                                                     "-u",
                                                     "NVCC_PREPEND_FLAGS",
                                                     "-u",
                                                     "NVCC_APPEND_FLAGS",
                                                     "-u",
                                                     "NVCC_CCBIN",
                                                     "-u",
                                                     "CUDACXX",
                                                     "-u",
                                                     "CUDAHOSTCXX",
                                                     "PATH=/usr/bin:/bin",
                                                     compiler.string(),
                                                     "-arch=sm_80",
                                                     "--cudart=shared",
                                                     (cuda / "main.cu").string(),
                                                     "-o",
                                                     executable.string()});
                ASSERT_EQ(result.status, 0) << result.output;
                EXPECT_EQ(execute(executable).status, 0);
                const auto info = read_runtime_elf(executable);
                EXPECT_TRUE(info.no_default_lib);
                EXPECT_EQ(fs::canonical(info.interpreter), runtime_loader(system));
            }
            put(profile, contents + "# Begin Kez native CUDA runtime\n");
            EXPECT_EXIT(configure_native_cuda(cuda, directory / "native-system"),
                        testing::ExitedWithCode(EXIT_FAILURE),
                        "Malformed Kez native runtime block");
            put(profile, contents);
        }
        if (!tested) GTEST_SKIP();
    }
}  // namespace runtime_tests
