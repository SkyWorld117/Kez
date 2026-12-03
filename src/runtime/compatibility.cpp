/** @file compatibility.cpp
 * @brief Static image preflight, runtime identities and Fortran module checks.
 */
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
#include <utils/process.hpp>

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

    std::string base_identity(const fs::path& system) {
        const auto contract = system / "share/kez/compatibility.conf";
        std::error_code error;
        if (fs::is_regular_file(contract, error))
            return required(read_values(contract), "image_id");
        // Existing development systems can be upgraded by kez init. The ELF
        // build ID still prevents silently changing an unversioned base.
        return "unversioned:" + elf_identity(system / "lib/libc.so.6");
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

fs::path recorded_cxx_runtime(const fs::path& profile) {
    std::error_code error;
    const auto path = profile / ".kez-runtime-identity";
    if (!fs::is_regular_file(path, error)) return {};
    return compatibility_path(required(read_values(path), "cxx_runtime"));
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

void check_fortran_modules(const fs::path& compiler, const std::vector<fs::path>& modules) {
    if (modules.empty()) fail("Fortran compatibility check requires at least one module");
    std::vector<fs::path> paths;
    for (const auto& module : modules) {
        const auto path   = compatibility_path(module);
        const auto name   = module.stem().string();
        const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
        if (module.extension() != ".mod" || name.empty() || !letter(name[0]) ||
            !std::all_of(name.begin(), name.end(),
                         [&](char c) { return letter(c) || (c >= '0' && c <= '9') || c == '_'; }))
            fail("Invalid Fortran module path: " + module.string());
        std::error_code error;
        if (!fs::is_regular_file(path, error))
            fail("Missing Fortran dependency module: " + module.string());
        // Preserve the exported name when the module is a symlink into another package.
        paths.push_back(fs::absolute(module, error));
        if (error) fail("Cannot resolve Fortran module path: " + error.message());
    }
    std::error_code error;
    const auto temporary_root = fs::temp_directory_path(error);
    if (error) fail("Cannot find temporary directory: " + error.message());
    std::string temporary = (temporary_root / "kez-fortran-XXXXXX").string();
    if (!mkdtemp(temporary.data())) fail("Cannot create Fortran compatibility directory");
    const fs::path directory = temporary;
    const auto source        = directory / "probe.f90";
    std::string failure;
    for (const auto& module : paths) {
        write_file(source, "program kez_module_probe\n  use " + module.stem().string() +
                               ", only:\nend program\n");
        std::vector<std::string> command = {compiler.string(),
                                            "-c",
                                            source.string(),
                                            "-o",
                                            (directory / "probe.o").string(),
                                            "-I" + module.parent_path().string()};
        for (const auto& other : paths)
            if (other.parent_path() != module.parent_path())
                command.push_back("-I" + other.parent_path().string());
        const auto result = run_process(command, false, directory);
        if (result.status != 0) {
            failure = "Fortran module is incompatible with " + compiler.string() + ": " +
                      module.string() + "\n" + result.output;
            break;
        }
    }
    fs::remove_all(directory, error);
    if (error) fail("Cannot remove Fortran compatibility directory: " + error.message());
    if (!failure.empty()) fail(failure);
}

int run_compatibility_cli(const std::vector<std::string>& arguments) {
    if (!arguments.empty() && arguments[0] == "check-fortran") {
        if (arguments.size() < 4) fail("check-fortran requires a compiler and --module FILE");
        std::vector<fs::path> modules;
        for (std::size_t index = 2; index < arguments.size(); index += 2) {
            if (arguments[index] != "--module" || index + 1 == arguments.size())
                fail("Invalid check-fortran option: " + arguments[index]);
            modules.emplace_back(arguments[index + 1]);
        }
        // MPI and compiler drivers can dispatch by argv[0]; retain their alias.
        std::error_code error;
        const auto compiler = fs::absolute(arguments[1], error).lexically_normal();
        if (error) fail("Cannot resolve Fortran compiler: " + error.message());
        check_fortran_modules(compiler, modules);
        return 0;
    }
    if (arguments.empty() || (arguments[0] != "preflight" && arguments[0] != "check-profile" &&
                              arguments[0] != "materialize-python"))
        return -1;
    if (arguments.size() < 2) fail("Compatibility command requires a prefix");
    const auto prefix = compatibility_path(arguments[1]);
    std::map<std::string, std::string> options;
    for (std::size_t index = 2; index < arguments.size(); index += 2) {
        const auto& key = arguments[index];
        if ((key != "--system" && key != "--cxx-runtime-root") || index + 1 == arguments.size())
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
    return 0;
}
