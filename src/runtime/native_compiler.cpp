/** @file native_compiler.cpp
 * @brief Private runtime defaults consumed directly by original compiler drivers.
 */
#include <elf.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <runtime/compiler_wrapper.hpp>
#include <runtime/elf_runtime.hpp>
#include <runtime/native_compiler.hpp>
#include <sstream>
#include <string>
#include <utils/colored_io.hpp>
#include <utils/process.hpp>

namespace fs = std::filesystem;
namespace {
    [[noreturn]] void fail(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }

    fs::path checked_path(const fs::path& input) {
        std::error_code error;
        auto path = fs::absolute(input, error);
        if (error) fail("Cannot resolve native compiler path: " + input.string());
        path = fs::weakly_canonical(path, error);
        if (error || path.empty()) fail("Cannot resolve native compiler path: " + input.string());
        // GCC specs tokenize these paths themselves; shell quoting does not apply.
        const auto value = path.string();
        if (value.find_first_of("\"'`$%\\") != std::string::npos ||
            std::any_of(value.begin(), value.end(),
                        [](unsigned char c) { return std::isspace(c) || std::iscntrl(c); }))
            fail("Unsupported character in native compiler path: " + value);
        return path;
    }

    std::string read(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) fail("Cannot read native compiler configuration: " + path.string());
        std::string result((std::istreambuf_iterator<char>(input)), {});
        if (input.bad()) fail("Cannot read native compiler configuration: " + path.string());
        return result;
    }

    /** @brief Replace a changed configuration while preserving the original file mode. */
    void write_changed(const fs::path& path, const std::string& contents) {
        std::error_code error;
        if (fs::is_regular_file(path, error) && read(path) == contents) return;
        fs::create_directories(path.parent_path(), error);
        if (error) fail("Cannot create native compiler configuration: " + error.message());
        const int lock = open((path.string() + ".lock").c_str(), O_CREAT | O_RDWR, 0600);
        if (lock < 0 || flock(lock, LOCK_EX)) fail("Cannot lock native compiler configuration");
        if (fs::is_regular_file(path, error) && read(path) == contents) {
            close(lock);
            return;
        }
        struct stat attributes {};
        const auto mode = stat(path.c_str(), &attributes) == 0 ? attributes.st_mode & 0777 : 0644;
        const auto temporary = path.string() + ".tmp-" + std::to_string(getpid());
        std::ofstream output(temporary, std::ios::binary);
        output << contents;
        output.close();
        if (!output || chmod(temporary.c_str(), mode))
            fail("Cannot write native compiler configuration: " + path.string());
        fs::rename(temporary, path, error);
        if (error) fail("Cannot replace native compiler configuration: " + error.message());
        close(lock);
    }

    /** @brief Query GNU GCC without inheriting another compiler's support selection. */
    std::string gcc_value(const fs::path& compiler, const std::string& option) {
        const auto result =
            run_process({"/usr/bin/env", "-u", "GCC_EXEC_PREFIX", "-u", "COMPILER_PATH", "-u",
                         "LIBRARY_PATH", (compiler / "bin/gcc").string(), option});
        if (result.status) fail("Cannot query GNU compiler: " + result.output);
        auto value = result.output;
        while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
        if (value.empty()) fail("Empty GNU compiler response: " + option);
        return value;
    }

    std::string spec_value(const std::string& specs, const std::string& name) {
        const auto marker = "*" + name + ":\n";
        std::string value;
        std::size_t position = 0;
        bool found           = false;
        while ((position = specs.find(marker, position)) != std::string::npos) {
            position += marker.size();
            const auto end = specs.find("\n\n", position);
            auto body      = specs.substr(position, end - position);
            if (!body.empty() && body.front() == '+')
                value += ' ' + body.substr(1);
            else
                value = std::move(body);
            found = true;
        }
        if (!found) fail("GNU compiler lacks spec: " + name);
        return value;
    }

    std::string without_native_block(std::string profile, const std::string& kind) {
        const std::string begin = "# Begin Kez native " + kind + " runtime\n";
        const std::string end   = "# End Kez native " + kind + " runtime\n";
        const auto first        = profile.find(begin);
        if (first == std::string::npos) {
            if (profile.find(end) != std::string::npos) fail("Malformed Kez native runtime block");
            if (!profile.empty() && profile.back() != '\n') profile += '\n';
            return profile;
        }
        const auto last = profile.find(end, first + begin.size());
        if (last == std::string::npos ||
            profile.find(begin, first + begin.size()) != std::string::npos ||
            profile.find(end, last + end.size()) != std::string::npos)
            fail("Malformed Kez native runtime block");
        profile.erase(first, last + end.size() - first);
        return profile;
    }

    void update_defaults(const fs::path& path, const std::string& body) {
        std::error_code error;
        auto contents = fs::exists(path, error) ? read(path) : std::string();
        contents      = without_native_block(std::move(contents), "compiler");
        contents +=
            "# Begin Kez native compiler runtime\n" + body + "# End Kez native compiler runtime\n";
        write_changed(path, contents);
    }

    /** @brief Locate flat and target-specific native compiler runtime libraries.
     * LLVM's per-target installation puts libomp under lib/<triple>. Inspect
     * ELF metadata instead of guessing triples. Foreign toolchain assets never
     * enter native RPATHs.
     */
    std::vector<fs::path> compiler_library_directories(const fs::path& compiler,
                                                       const fs::path& system) {
        const auto native = read_runtime_elf(runtime_loader(system), true);
        std::vector<fs::path> result;
        std::error_code error;
        for (const char* name : {"lib", "lib64"}) {
            const auto root = compiler / name;
            if (!fs::is_directory(root, error)) continue;
            result.push_back(root);
            fs::directory_iterator directories(root, error), end;
            if (error) fail("Cannot inspect compiler libraries: " + error.message());
            while (directories != end) {
                const auto path = directories->path();
                if (directories->is_directory(error) && !directories->is_symlink(error)) {
                    fs::directory_iterator files(path, error);
                    if (error) fail("Cannot inspect compiler libraries: " + error.message());
                    while (files != end) {
                        if (files->is_regular_file(error)) {
                            const auto info = read_runtime_elf(files->path());
                            if (info.elf && info.type == ET_DYN && !info.soname.empty() &&
                                info.elf_class == native.elf_class &&
                                info.machine == native.machine) {
                                result.push_back(path);
                                break;
                            }
                        }
                        files.increment(error);
                        if (error) fail("Cannot inspect compiler libraries: " + error.message());
                    }
                }
                directories.increment(error);
                if (error) fail("Cannot inspect compiler libraries: " + error.message());
            }
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    fs::path prepare_sysroot(const fs::path& system) {
        const auto root = system / "share/kez/sysroot";
        std::error_code error;
        fs::create_directories(root, error);
        if (error) fail("Cannot create native compiler sysroot: " + error.message());
        for (const auto& name : {"usr", "lib", "lib64"}) {
            // The ABI loader belongs to glibc's lib directory. usr/lib64 still
            // exposes GNU runtimes through the usr -> system link.
            const auto target =
                (std::string(name) == "usr" ? system : system / "lib").lexically_relative(root);
            const auto link = root / name;
            if (fs::is_symlink(link, error) && fs::read_symlink(link, error) == target) continue;
            if (fs::is_symlink(link, error)) {
                const auto temporary = link.string() + ".tmp-" + std::to_string(getpid());
                fs::create_directory_symlink(target, temporary, error);
                if (!error) fs::rename(temporary, link, error);
                if (error) fail("Cannot update native compiler sysroot: " + error.message());
                continue;
            }
            if (fs::exists(link, error) || fs::is_symlink(link, error))
                fail("Unexpected native compiler sysroot entry: " + link.string());
            fs::create_directory_symlink(target, link, error);
            if (error && error != std::errc::file_exists)
                fail("Cannot prepare native compiler sysroot: " + error.message());
        }
        return root;
    }
}  // namespace

std::vector<std::string> native_compiler_drivers(const std::string& kind, bool include_aliases) {
    if (kind == "gnu") return {"gcc", "g++", "gfortran"};
    if (kind == "clang") {
        if (include_aliases)
            return {"clang", "clang++", "flang", "clang-cpp", "clang-cl", "flang-new", "aof"};
        return {"clang", "clang++", "flang"};
    }
    if (kind == "intel") return {"icx", "icpx", "ifx"};
    if (kind == "nvhpc") {
        if (include_aliases) return {"nvc", "nvc++", "nvfortran", "nvcc"};
        return {"nvc", "nvc++", "nvfortran"};
    }
    fail("Unsupported native compiler kind: " + kind);
}

void configure_native_compiler(const std::string& kind, const fs::path& compiler_path,
                               const fs::path& system_path, const fs::path& runtime_path) {
    const auto tools    = native_compiler_drivers(kind, true);
    const auto compiler = checked_path(compiler_path);
    const auto system   = checked_path(system_path);
    const auto runtime  = runtime_path.empty() ? system : checked_path(runtime_path);
    const auto loader   = runtime_loader(system);
    std::error_code error;
    if (std::none_of(tools.begin(), tools.end(), [&](const auto& name) {
            return fs::is_regular_file(compiler / "bin" / name, error);
        }))
        fail("No native compiler drivers found under " + compiler.string());
    if (kind == "gnu") {
        configure_native_gnu(compiler, system);
        return;
    }
    const auto config_directory = compiler / "bin";
    const auto relative         = [&](const fs::path& path, const std::string& anchor) {
        return anchor + '/' + path.lexically_relative(config_directory).generic_string();
    };
    const auto libraries = compiler_library_directories(compiler, system);
    if (kind == "nvhpc") {
        const auto support = fs::path(gcc_value(system, "-print-libgcc-file-name")).parent_path();
        const auto version = gcc_value(system, "-dumpfullversion");
        unsigned int major = 0, minor = 0, patch = 0;
        char dot = 0;
        std::istringstream numbers(version);
        if (!(numbers >> major >> dot) || dot != '.' || !(numbers >> minor >> dot) || dot != '.' ||
            !(numbers >> patch))
            fail("Invalid bootstrap GCC version: " + version);
        const auto triple = gcc_value(system, "-dumpmachine");
        const auto cxx    = system / "include/c++" / version;
        std::string body =
            "set KEZ_SYSTEM=" + relative(system, "$DRIVERDIR") + ";\n" +
            "set LDDIR=$KEZ_SYSTEM/bin;\nset DEFLIBDIR=$KEZ_SYSTEM/lib;\n"
            "set DEFSTDOBJDIR=$KEZ_SYSTEM/lib;\nset LDSO=$KEZ_SYSTEM/lib/" +
            loader.filename().string() + ";\nset GCCDIR=" + relative(support, "$DRIVERDIR") +
            ";\nset GCCDOTVERSION=" + version +
            ";\nset GCCVERSION=" + std::to_string(major * 10000 + minor * 100 + patch) +
            ";\nset G77DIR=$GCCDIR;\nset GCCINC=$GCCDIR/include $KEZ_SYSTEM/include /usr/include;\n"
            "set GPPDIR=" +
            relative(cxx, "$DRIVERDIR") + ' ' + relative(cxx / triple, "$DRIVERDIR") + ' ' +
            relative(cxx / "backward", "$DRIVERDIR") +
            " $GCCDIR/include $KEZ_SYSTEM/include /usr/include;\nset SITELIB=" +
            "$KEZ_CXX_RUNTIME/lib64 $KEZ_SYSTEM/lib;\n"
            "variable KEZ_CXX_RUNTIME is environment(KEZ_CXX_RUNTIME) default($KEZ_SYSTEM);\n";
        // NVHPC independently derives these from its GNU support compiler. Keep
        // that compiler for headers/start files, but select shared libraries
        // from the invocation's provider, including its earlier implicit RPATH.
        body += "set GCCLIBS=-L$KEZ_CXX_RUNTIME/lib64;\n"
                "set GCCRPATH=$ifn($lor($STATICLIB,$PARTIALLINK),"
                "-rpath $KEZ_CXX_RUNTIME/lib64);\n";
        // NVHPC otherwise searches only GCCDIR for this archive, while Kez's
        // bootstrap GCC installs it alongside the other GNU runtime libraries.
        const fs::path atomic = gcc_value(system, "-print-file-name=libatomic.a");
        if (fs::is_regular_file(atomic, error))
            body +=
                "set LIBATOMICSTATICDIR=" + relative(atomic.parent_path(), "$DRIVERDIR") + ";\n";
        // STATICLIB describes full static linking; ISSTATIC also includes
        // -static-nvidia, which still needs the private shared system runtime.
        // Use LDARGS directly because -static-nvidia suppresses SITERPATH.
        body += "append LDARGS=$ifn($lor($STATICLIB,$PARTIALLINK),"
                "--disable-new-dtags -z nodefaultlib "
                "-rpath \\$ORIGIN -rpath \\$ORIGIN/../lib -rpath \\$ORIGIN/../lib64";
        body += " -rpath $KEZ_CXX_RUNTIME/lib64 -rpath $KEZ_SYSTEM/lib -rpath $KEZ_SYSTEM/lib64";
        for (const auto& library : libraries) body += " -rpath " + relative(library, "$DRIVERDIR");
        body += ");\n";
        update_defaults(config_directory / "siterc", body);
        install_compiler_wrappers(kind, compiler, system, runtime, libraries);
        // NVHPC also exposes an NVCC dispatcher and versioned CUDA toolkits.
        // Both routes must enter a launcher with the same private host defaults.
        const auto cuda = compiler.parent_path() / "cuda";
        if (fs::is_directory(cuda, error)) {
            fs::directory_iterator kits(cuda, error), end;
            for (; !error && kits != end; kits.increment(error)) {
                if (kits->is_symlink(error) || !kits->is_directory(error)) continue;
                const auto profile = kits->path() / "bin/nvcc.profile";
                if (!fs::exists(profile, error)) continue;
                const auto toolkit = fs::canonical(profile, error).parent_path().parent_path();
                if (error) fail("Cannot locate bundled CUDA toolkit: " + error.message());
                configure_native_cuda(toolkit, system);
            }
            if (error) fail("Cannot inspect bundled CUDA toolkits: " + error.message());
        }
        return;
    }
    const auto sysroot = prepare_sysroot(system);
    for (unsigned language = 0; language < tools.size(); ++language) {
        if (!fs::is_regular_file(config_directory / tools[language], error)) continue;
        const bool intel_fortran = kind == "intel" && language == 2;
        const auto anchor        = intel_fortran ? std::string() : "<CFGDIR>";
        const auto path          = [&](const fs::path& value) {
            return intel_fortran ? value.string() : relative(value, anchor);
        };
        std::string body;
        if (intel_fortran)
            body = "-gcc-name=" + (system / "bin/gcc").string() + '\n';
        else {
            body = "--gcc-toolchain=" + path(system) + "\n--sysroot=" + path(sysroot) + "\n-B" +
                   path(system / "bin") + "\n-fuse-ld=bfd\n";
            const bool fortran = tools[language] == "flang" || tools[language] == "flang-new" ||
                                 tools[language] == "aof";
            if (!fortran) body += "--dyld-prefix=" + path(sysroot) + '\n';
            if (!fortran) body += "-idirafter /usr/include\n";
        }
        // Link-mode-dependent flags belong to the launcher, not the shared cfg.
        update_defaults(config_directory / (tools[language] + ".cfg"), body);
    }
    install_compiler_wrappers(kind, compiler, system, runtime, libraries);
}

void configure_native_gnu(const fs::path& compiler_path, const fs::path& system_path) {
    const auto compiler = checked_path(compiler_path);
    const auto system   = checked_path(system_path);
    (void) runtime_loader(system);
    (void) prepare_sysroot(system);
    const auto path     = checked_path(gcc_value(compiler, "-print-file-name=specs"));
    const auto relative = path.lexically_relative(compiler);
    if (relative.empty() || *relative.begin() == "..")
        fail("GNU specs escape the compiler installation: " + path.string());
    auto specs          = without_native_block(read(path), "GNU");
    const auto previous = spec_value(specs, "link");
    // GCC's separated -L arguments are forwarded after this substitution. Keep
    // build-time search paths usable; installation finalization removes scratch
    // and stub paths and applies the declared dependency/import boundaries.
    const auto flags = "-L%:getenv(KEZ_CXX_RUNTIME /lib64) "
                       "%{!static:%{!static-pie:%{!r:%{!nostdlib:%{!nostartfiles:"
                       "--disable-new-dtags -z nodefaultlib "
                       "-rpath=%:getenv(KEZ_CXX_RUNTIME /lib64) "
                       "%{L*:-rpath=%*} "
                       "-rpath=$ORIGIN -rpath=$ORIGIN/../lib -rpath=$ORIGIN/../lib64 "
                       "-rpath=" +
                       (compiler / "lib64").string() + " -rpath=" + (compiler / "lib").string() +
                       " -rpath=" + (system / "lib").string() +
                       " -rpath=" + (system / "lib64").string() + "}}}}} ";
    specs += "# Begin Kez native GNU runtime\n*self_spec:\n+ -B" + (system / "bin").string() +
             "\n\n*link:\n" + flags + previous + "\n\n# End Kez native GNU runtime\n";
    write_changed(path, specs);
    install_compiler_wrappers("gnu", compiler, system, compiler);
}

void configure_native_cuda(const fs::path& toolkit_path, const fs::path& system_path) {
    const auto toolkit      = checked_path(toolkit_path);
    const auto system       = checked_path(system_path);
    const auto profile_path = toolkit / "bin/nvcc.profile";
    std::error_code error;
    if (!fs::is_regular_file(toolkit / "bin/nvcc", error) ||
        !fs::is_regular_file(profile_path, error))
        fail("Incomplete CUDA installation: " + toolkit.string());
    auto profile = without_native_block(read(profile_path), "CUDA");
    configure_native_gnu(system, system);
    const auto relative = system.lexically_relative(toolkit / "bin");
    if (relative.empty()) fail("Cannot locate the CUDA private system relatively");
    profile += "# Begin Kez native CUDA runtime\n"
               "KEZ_CUDA_SYSTEM = $(_HERE_)/" +
               relative.generic_string() +
               "\n"
               "KEZ_CXX_RUNTIME ?= $(KEZ_CUDA_SYSTEM)\n"
               "compiler-bindir = $(KEZ_CUDA_SYSTEM)/bin\n"
               "PATH += $(KEZ_CUDA_SYSTEM)/bin:\n"
               "LIBRARIES += \"-L$(KEZ_CXX_RUNTIME)/lib64\" $(_SPACE_)\n"
               "# End Kez native CUDA runtime\n";
    write_changed(profile_path, profile);
    install_compiler_wrappers("cuda", toolkit, system, system);
}
