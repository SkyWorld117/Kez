/** @file compatibility.cpp
 * @brief Static image preflight, runtime identities and private compiler wrappers.
 */
#include <elf.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <runtime/compatibility.hpp>
#include <runtime/elf_runtime.hpp>
#include <sstream>
#include <utils/colored_io.hpp>

namespace fs = std::filesystem;
namespace {
    [[noreturn]] void fail(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }

    std::map<std::string, std::string> read_values(const fs::path& path) {
        std::ifstream input(path);
        if (!input) fail("Cannot read compatibility contract: " + path.string());
        std::map<std::string, std::string> values;
        std::string line;
        while (std::getline(input, line)) {
            const auto separator = line.find('=');
            if (separator == std::string::npos || separator == 0 ||
                !values.emplace(line.substr(0, separator), line.substr(separator + 1)).second)
                fail("Invalid compatibility contract: " + path.string());
        }
        if (!input.eof()) fail("Cannot read compatibility contract: " + path.string());
        return values;
    }

    std::string required(const std::map<std::string, std::string>& values,
                         const std::string& name) {
        const auto found = values.find(name);
        if (found == values.end() || found->second.empty()) fail("Missing compatibility " + name);
        return found->second;
    }

    std::array<unsigned int, 3> kernel_version(const std::string& version, bool host = false) {
        std::array<unsigned int, 3> parts {};
        std::size_t position = 0;
        for (unsigned int index = 0; index < 3; ++index) {
            if (position == version.size() && index == 2) break;
            const auto start = position;
            while (position < version.size() && version[position] >= '0' &&
                   version[position] <= '9') {
                if (parts[index] > 100000) fail("Invalid minimum kernel: " + version);
                parts[index] = parts[index] * 10 + version[position++] - '0';
            }
            if (start == position) fail("Invalid kernel version: " + version);
            if (position == version.size()) break;
            if (version[position] != '.') {
                if (host) break;
                fail("Invalid minimum kernel: " + version);
            }
            ++position;
            if (index == 2 && !host) fail("Invalid minimum kernel: " + version);
        }
        return parts;
    }

    std::string quote(const std::string& value) {
        std::string result = "'";
        for (char character : value)
            result += character == '\'' ? "'\\''" : std::string(1, character);
        return result + "'";
    }

    void write_file(const fs::path& path, const std::string& contents, bool executable = false) {
        const auto temporary = fs::path(path.string() + ".tmp-" + std::to_string(getpid()));
        std::ofstream output(temporary);
        output << contents;
        output.close();
        if (!output) fail("Cannot write compatibility file: " + temporary.string());
        if (executable && chmod(temporary.c_str(), 0755) != 0)
            fail("Cannot chmod " + temporary.string());
        std::error_code error;
        fs::rename(temporary, path, error);
        if (error) fail("Cannot replace compatibility file: " + error.message());
    }

    fs::path compatibility_path(const fs::path& path) {
        std::error_code error;
        auto result = fs::absolute(path, error);
        if (error) fail("Cannot resolve compatibility path: " + path.string());
        result = fs::weakly_canonical(result, error);
        if (error) fail("Cannot resolve compatibility path: " + path.string());
        return result;
    }

    // Content identity for toolchains built without GNU build-ID notes. This
    // detects replacement; image integrity is separately covered by SHA-256.
    std::string elf_identity(const fs::path& path) {
        const auto info = read_runtime_elf(path);
        if (!info.build_id.empty()) return info.build_id;
        std::ifstream input(path, std::ios::binary);
        if (!input) fail("Cannot identify runtime library: " + path.string());
        std::uint64_t hash = 14695981039346656037ull;
        char buffer[65536];
        while (input.read(buffer, sizeof(buffer)) || input.gcount())
            for (std::streamsize i = 0; i < input.gcount(); ++i)
                hash = (hash ^ static_cast<unsigned char>(buffer[i])) * 1099511628211ull;
        if (!input.eof()) fail("Cannot hash runtime library: " + path.string());
        std::ostringstream result;
        result << "fnv1a64:" << std::hex << hash;
        return result.str();
    }

    void symlink(const fs::path& target, const fs::path& path) {
        std::error_code error;
        if (fs::is_symlink(path, error)) {
            const auto previous = fs::read_symlink(path, error);
            if (error) fail("Cannot inspect sysroot link: " + error.message());
            if (previous == target) return;
            fs::remove(path, error);
            if (error) fail("Cannot replace sysroot link: " + error.message());
        }
        fs::create_directory_symlink(target, path, error);
        if (error) fail("Cannot configure sysroot: " + error.message());
    }

    std::string base_identity(const fs::path& system) {
        const auto contract = system / "share/kez/compatibility.conf";
        std::error_code error;
        if (fs::is_regular_file(contract, error))
            return required(read_values(contract), "image_id");
        // Existing development systems can be upgraded by kez init. The ELF
        // build ID still prevents silently changing an unversioned base.
        return "unversioned:" + elf_identity(system / "lib/libc.so.6");
    }

    /** @brief Locate flat and target-specific native compiler runtime libraries.
     * LLVM's per-target installation puts libomp under lib/<triple>. Inspect
     * ELF metadata instead of guessing triples or executing a driver at every
     * compiler invocation. Foreign toolchain assets never enter native RPATHs.
     */
    std::vector<fs::path> compiler_library_directories(const fs::path& compiler,
                                                       const fs::path& system) {
        const auto native = read_runtime_elf(runtime_loader(system));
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
}  // namespace

void check_runtime_platform(const fs::path& system) {
    const auto contract = read_values(system / "share/kez/compatibility.conf");
    struct utsname host {};
    if (uname(&host) != 0) fail("Cannot identify host kernel");
    if (required(contract, "format") != "1") fail("Unsupported compatibility contract format");
    if (required(contract, "machine") != host.machine)
        fail("System image CPU architecture mismatch");
    const auto minimum = required(contract, "minimum_kernel");
    if (kernel_version(host.release, true) < kernel_version(minimum))
        fail("System image requires Linux " + minimum + "; host is " + host.release);
    const auto isa = required(contract, "cpu_baseline");
#if defined(__x86_64__)
    bool compatible = isa == "x86-64";
    if (isa == "x86-64-v2" || isa == "x86-64-v3" || isa == "x86-64-v4") {
        __builtin_cpu_init();
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        const bool cx16 = __get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & (1u << 13));
        const bool lahf = __get_cpuid(0x80000001, &eax, &ebx, &ecx, &edx) && (ecx & 1u);
        compatible      = cx16 && lahf && __builtin_cpu_supports("popcnt") &&
                          __builtin_cpu_supports("sse3") && __builtin_cpu_supports("ssse3") &&
                          __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("sse4.2");
        if (isa != "x86-64-v2")
            compatible = compatible && __builtin_cpu_supports("avx2") &&
                         __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
                         __builtin_cpu_supports("f16c") && __builtin_cpu_supports("fma") &&
                         __builtin_cpu_supports("lzcnt") && __builtin_cpu_supports("movbe") &&
                         __builtin_cpu_supports("xsave");
        if (isa == "x86-64-v4")
            compatible = compatible && __builtin_cpu_supports("avx512f") &&
                         __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512cd") &&
                         __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl");
    }
#else
    const bool compatible = isa == "armv8-a";
#endif
    if (!compatible) fail("System image CPU baseline is unsupported: " + isa);
    required(contract, "image_id");
}

void runtime_profile_identity(const fs::path& profile, const fs::path& system,
                              const fs::path& cxx_runtime, bool record, bool replace) {
    const auto path = profile / ".kez-runtime-identity";
    std::error_code error;
    const bool exists = fs::is_regular_file(path, error);
    if (!exists && !record) return;
    fs::path selected = cxx_runtime;
    if (selected.empty() && exists && !record)
        selected = required(read_values(path), "cxx_runtime");
    const auto runtime = compatibility_path(selected.empty() ? system : selected);
    const auto library = runtime / "lib64/libstdc++.so.6";
    const std::string identity =
        "image_id=" + base_identity(system) + "\nsystem=" + compatibility_path(system).string() +
        "\ncxx_runtime=" + runtime.string() + "\ncxx_build_id=" + elf_identity(library) +
        "\ngcc_build_id=" + elf_identity(runtime / "lib64/libgcc_s.so.1") + "\n";
    if (record) fs::create_directories(profile, error);
    if (error) fail("Cannot create runtime profile: " + error.message());
    int descriptor = -1;
    if (record) {
        descriptor = open((profile / ".kez-profile.lock").c_str(), O_CREAT | O_RDWR, 0600);
        if (descriptor < 0 || flock(descriptor, LOCK_EX) != 0) fail("Cannot lock runtime profile");
    }
    std::ifstream input(path);
    const std::string previous((std::istreambuf_iterator<char>(input)), {});
    if (input.is_open() && previous != identity && !replace)
        fail("Runtime identity changed for " + profile.string() +
             "; explicitly run kez runtime revalidate with its dependency/import options");
    if (record) write_file(path, identity);
    if (descriptor >= 0) close(descriptor);
}

int run_compatibility_cli(const std::vector<std::string>& arguments) {
    if (arguments.empty() ||
        (arguments[0] != "preflight" && arguments[0] != "check-profile" &&
         arguments[0] != "create-toolchain" && arguments[0] != "materialize-python"))
        return -1;
    if (arguments.size() < 2) fail("Compatibility command requires a prefix");
    const auto prefix = compatibility_path(arguments[1]);
    std::map<std::string, std::string> options;
    for (std::size_t index = 2; index < arguments.size(); index += 2) {
        const auto& key = arguments[index];
        if ((key != "--system" && key != "--compiler-kind" && key != "--compiler-prefix" &&
             key != "--cxx-runtime-root") ||
            index + 1 == arguments.size())
            fail("Invalid compatibility option: " + key);
        options[key] = arguments[index + 1];
    }
    if (arguments[0] == "preflight") {
        check_runtime_platform(prefix);
        SUCCESS("System image is compatible with this host");
        return 0;
    }
    if (arguments[0] == "materialize-python") {
        const auto python   = prefix / "bin/python";
        const auto original = compatibility_path(python);
        if (!read_runtime_elf(original).elf) fail("Virtual environment Python is not ELF");
        std::error_code error;
        if (fs::is_symlink(python, error)) {
            const auto temporary = prefix / "bin/.kez-python-copy";
            fs::copy_file(original, temporary, fs::copy_options::overwrite_existing, error);
            if (error) fail("Cannot copy virtual environment Python: " + error.message());
            fs::rename(temporary, python, error);
            if (error) fail("Cannot replace virtual environment Python: " + error.message());
            fs::directory_iterator iterator(prefix / "bin", error), end;
            if (error) fail("Cannot scan virtual environment Python aliases: " + error.message());
            while (iterator != end) {
                const auto path  = iterator->path();
                const bool alias = iterator->is_symlink(error);
                if (error) fail("Cannot inspect Python alias: " + error.message());
                if (path.filename().string().rfind("python", 0) == 0 && alias &&
                    compatibility_path(path) == original) {
                    fs::remove(path, error);
                    if (error) fail("Cannot remove Python alias: " + error.message());
                    fs::create_symlink("python", path, error);
                    if (error) fail("Cannot replace Python alias: " + error.message());
                }
                iterator.increment(error);
                if (error) fail("Cannot scan Python aliases: " + error.message());
            }
        }
        return 0;
    }
    const auto system = compatibility_path(required(options, "--system"));
    const auto cxx    = options.count("--cxx-runtime-root")
                            ? compatibility_path(options["--cxx-runtime-root"])
                            : fs::path();
    if (arguments[0] == "check-profile") {
        check_runtime_platform(system);
        runtime_profile_identity(prefix, system, cxx, false);
        return 0;
    }
    const auto kind = required(options, "--compiler-kind");
    if (kind != "nvhpc" && kind != "intel" && kind != "gnu" && kind != "clang")
        fail("Unsupported compiler kind: " + kind);
    const auto compiler = compatibility_path(required(options, "--compiler-prefix"));
    const auto& gnu     = system;
    const auto cxx_root = cxx.empty() ? system : cxx;
    const auto clang_libraries =
        kind == "clang" ? compiler_library_directories(compiler, system) : std::vector<fs::path> {};
    std::error_code error;
    fs::create_directories(prefix / "bin", error);
    fs::create_directories(prefix / "sysroot", error);
    if (error) fail("Cannot create compiler profile: " + error.message());
    const int lock = open((prefix / ".kez-toolchain.lock").c_str(), O_CREAT | O_RDWR, 0600);
    if (lock < 0 || flock(lock, LOCK_EX) != 0) fail("Cannot lock compiler profile");
    symlink(system, prefix / "sysroot/usr");
    symlink(system / "lib", prefix / "sysroot/lib");
    symlink(system / "lib64", prefix / "sysroot/lib64");
    write_file(prefix / "nvhpc.rc",
               "set DEFLIBDIR=" + system.string() + "/lib;\nset DEFSTDOBJDIR=" + system.string() +
                   "/lib;\nset LDSO=" + runtime_loader(system).string() + ";\n");
    const std::array<std::string, 3> tools =
        kind == "nvhpc"   ? std::array<std::string, 3> {"nvc", "nvc++", "nvfortran"}
        : kind == "intel" ? std::array<std::string, 3> {"icx", "icpx", "ifx"}
        : kind == "clang" ? std::array<std::string, 3> {"clang", "clang++", "flang"}
                          : std::array<std::string, 3> {"gcc", "g++", "gfortran"};
    const std::array<std::string, 3> names = {"cc", "c++", "fc"};
    unsigned int available                 = 0;
    for (unsigned int index = 0; index < tools.size(); ++index) {
        const auto tool = compiler / "bin" / tools[index];
        if (!fs::is_regular_file(tool, error)) {
            // A C/C++-only SDK or GNU installation remains usable. A project
            // requiring an absent language gets no misleading stale wrapper.
            fs::remove(prefix / "bin" / names[index], error);
            continue;
        }
        ++available;
        std::string script = "#!/bin/sh\nset -eu\n";
        if (kind == "nvhpc")
            script += "export NVLOCALRC=" + quote((prefix / "nvhpc.rc").string()) + "\n";
        script +=
            "kez_link=yes\nkez_pin=yes\nfor kez_argument do\n"
            "  case $kez_argument in\n"
            "    "
            "-c|-E|-S|-fsyntax-only|-M|-MM|--version|-V|-dump*|-print-*|-nostdlib|-nostartfiles|-"
            "nodefaultlibs|-r) kez_link=no ;;\n"
            "    -static|-static-pie) kez_pin=no ;;\n"
            "  esac\ndone\nif [ \"$kez_link\" = yes ]; then\n"
            "  if [ \"$kez_pin\" = yes ]; then\n"
            "    set -- -Wl,--push-state,--no-as-needed -lstdc++ -lgcc_s -Wl,--pop-state \"$@\"\n"
            "  fi\n  set -- " +
            quote("-L" + (cxx_root / "lib64").string()) + " " +
            quote("-Wl,-rpath," + (cxx_root / "lib64").string()) + " " +
            quote("-Wl,--dynamic-linker," + runtime_loader(system).string()) + " " +
            quote("-Wl,-rpath," + (system / "lib").string()) + " " +
            quote("-Wl,-rpath," + (system / "lib64").string());
        if (kind != "gnu") script += " " + quote("-Wl,-rpath," + (compiler / "lib").string());
        for (const auto& directory : clang_libraries)
            script += " " + quote("-Wl,-rpath," + directory.string());
        if (kind == "clang") script += " -fuse-ld=bfd";
        script += " \"$@\"\nfi\n";
        script += "exec " + quote(tool.string());
        if (kind == "nvhpc" || kind == "clang" || (kind == "intel" && index != 2))
            script += " " + quote("--gcc-toolchain=" + gnu.string());
        if (kind == "clang" || (kind == "intel" && index != 2))
            script += " " + quote("--sysroot=" + (prefix / "sysroot").string());
        // Vendor Clang may default to LLD, which interprets glibc's absolute
        // linker-script paths relative to the synthetic sysroot. Use the private
        // GNU linker, consistently with the bootstrap toolchain.
        if (kind == "clang") script += " " + quote("-B" + (system / "bin").string());
        if (kind == "intel" && index == 2)
            script += " " + quote("-gcc-name=" + (gnu / "bin/gcc").string());
        // Clang otherwise promotes -I/usr/include ahead of its private sysroot.
        // Late fallback preserves the C++ headers' include_next ordering too.
        // GNU/NVHPC already classify this standard directory correctly.
        if ((kind == "clang" || kind == "intel") && index != 2)
            script += " -idirafter /usr/include";
        script += " \"$@\"\n";
        write_file(prefix / "bin" / names[index], script, true);
    }
    if (!available) fail("No compiler drivers found under " + compiler.string());
    close(lock);
    return 0;
}
