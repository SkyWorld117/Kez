/** @file compiler_wrapper.cpp
 * @brief Installed compiler entry points and invocation-local GNU runtime selection.
 */
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <runtime/compiler.hpp>
#include <runtime/compiler_wrapper.hpp>
#include <runtime/elf_runtime.hpp>
#include <runtime/native_compiler.hpp>
#include <sstream>
#include <utils/colored_io.hpp>

namespace fs = std::filesystem;
namespace {
    constexpr char marker[]     = "# Kez compiler launcher v1\n";
    constexpr char descriptor[] = ".kez-compiler.conf";

    [[noreturn]] void fail(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }

    fs::path full_path(const fs::path& path) {
        std::error_code error;
        auto result = fs::absolute(path, error);
        if (error) fail("Cannot resolve compiler path: " + path.string());
        result = fs::weakly_canonical(result, error);
        if (error) fail("Cannot resolve compiler path: " + path.string());
        return result;
    }

    bool regular(const fs::path& path) {
        std::error_code error;
        return fs::is_regular_file(path, error);
    }

    std::string read(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) fail("Cannot read compiler file: " + path.string());
        std::string text((std::istreambuf_iterator<char>(input)), {});
        if (input.bad()) fail("Cannot read compiler file: " + path.string());
        return text;
    }

    bool launcher(const fs::path& path) {
        std::ifstream input(path);
        char header[256] {}, stamp[sizeof(marker) - 1] {};
        input.getline(header, sizeof(header));
        if (!input || header[0] != '#' || header[1] != '!') return false;
        input.read(stamp, sizeof(stamp));
        return input.gcount() == static_cast<std::streamsize>(sizeof(stamp)) &&
               std::memcmp(stamp, marker, sizeof(stamp)) == 0;
    }

    void put(const fs::path& path, const std::string& contents, mode_t mode = 0644) {
        if (regular(path) && read(path) == contents) return;
        const auto temporary = path.string() + ".tmp-" + std::to_string(getpid());
        std::ofstream output(temporary, std::ios::binary);
        output << contents;
        output.close();
        if (!output || chmod(temporary.c_str(), mode))
            fail("Cannot write compiler file: " + path.string());
        std::error_code error;
        fs::rename(temporary, path, error);
        if (error) fail("Cannot replace compiler file: " + error.message());
    }

    std::string quote(const std::string& text) {
        std::string result = "'";
        for (const auto c : text) result += c == '\'' ? "'\\''" : std::string(1, c);
        return result + '\'';
    }

    std::string environment(const char* name) {
        const auto value = std::getenv(name);
        return value ? value : "";
    }

    /** @brief Read the installation descriptor; all stored paths are relative to its prefix. */
    CompilerEnvironment load(const fs::path& file, std::vector<fs::path>& libraries) {
        CompilerEnvironment value;
        value.compiler = full_path(file.parent_path().parent_path());
        std::istringstream input(read(file));
        std::map<std::string, std::string> fields;
        std::string line;
        while (std::getline(input, line)) {
            const auto separator = line.find('=');
            if (separator == std::string::npos)
                fail("Invalid compiler descriptor: " + file.string());
            const auto key = line.substr(0, separator), text = line.substr(separator + 1);
            if (key == "library")
                libraries.push_back((value.compiler / text).lexically_normal());
            else if (!fields.emplace(key, text).second)
                fail("Duplicate compiler descriptor field: " + key);
        }
        if (fields["format"] != "1" || fields["kind"].empty() || fields["system"].empty() ||
            fields["runtime"].empty())
            fail("Incomplete compiler descriptor: " + file.string());
        value.kind = fields["kind"];
        value.system =
            fields["system"] == "." ? value.compiler : full_path(value.compiler / fields["system"]);
        value.cxx_runtime = fields["runtime"] == "."
                                ? value.compiler
                                : full_path(value.compiler / fields["runtime"]);
        return value;
    }

    std::vector<std::string> words(const std::string& text) {
        std::vector<std::string> result;
        std::string word;
        char quoted  = 0;
        bool escaped = false, started = false;
        for (const char c : text) {
            if (escaped) {
                word += c;
                escaped = false;
                started = true;
            } else if (c == '\\' && quoted != '\'') {
                escaped = true;
                started = true;
            } else if ((c == '\'' || c == '"') && (!quoted || quoted == c)) {
                quoted  = quoted ? 0 : c;
                started = true;
            } else if (!quoted && std::isspace(static_cast<unsigned char>(c))) {
                if (started) {
                    result.push_back(word);
                    word.clear();
                    started = false;
                }
            } else {
                word += c;
                started = true;
            }
        }
        if (quoted || escaped) fail("Malformed compiler response file");
        if (started) result.push_back(word);
        return result;
    }

    /** @brief Inspect response files without changing the driver's original argument encoding. */
    void expand(const std::vector<std::string>& arguments, std::vector<std::string>& result,
                unsigned depth = 0) {
        if (depth > 16) fail("Compiler response files are nested too deeply");
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const auto& argument = arguments[i];
            if (argument.size() > 1 && argument[0] == '@')
                expand(words(read(argument.substr(1))), result, depth + 1);
            else
                result.push_back(argument);
        }
    }

    bool query(const std::vector<std::string>& arguments) {
        if (arguments.empty()) return true;
        if (arguments.size() == 1 && arguments[0] == "-v") return true;
        for (const auto& argument : arguments)
            if (argument == "--version" || argument == "--help" || argument == "-h" ||
                argument == "-V" || argument.rfind("-print-", 0) == 0 ||
                argument.rfind("-dump", 0) == 0 || argument.rfind("--list-", 0) == 0)
                return true;
        return false;
    }

    bool final_link(const std::vector<std::string>& arguments) {
        for (const auto& argument : arguments)
            if (argument == "-cc1" || argument == "-cc1as" || argument == "-fc1" ||
                argument == "-c" || argument == "--compile" || argument == "-E" ||
                argument == "-S" || argument == "-M" || argument == "-MM" ||
                argument == "-fsyntax-only" || argument == "-r" || argument == "-nostdlib" ||
                argument == "-nostartfiles" || argument == "-nodefaultlibs" ||
                argument == "--cuda-device-only" || argument == "--offload-device-only")
                return false;
        return true;
    }

    [[noreturn]] void execute(const fs::path& real, const fs::path& public_path,
                              const std::vector<std::string>& arguments) {
        std::vector<std::string> values = {public_path.string()};
        values.insert(values.end(), arguments.begin(), arguments.end());
        std::vector<char*> argv;
        for (auto& value : values) argv.push_back(value.data());
        argv.push_back(nullptr);
        execv(real.c_str(), argv.data());
        fail("Cannot execute compiler: " + real.string());
    }
}  // namespace

fs::path gcc_runtime_prefix(const std::string& selection, const fs::path& system_path,
                            const fs::path& compilers, const fs::path& fallback) {
    const auto system = full_path(system_path);
    fs::path root;
    if (selection.empty() || selection == "auto")
        root = fallback.empty() ? system : fallback;
    else if (selection == "system")
        root = system;
    else if (selection.rfind("gcc@", 0) == 0 || selection.rfind("gcc-", 0) == 0) {
        const auto version = selection.substr(4);
        if (version.empty() || version == "." || version == ".." ||
            version.find_first_of("/\\ \t\r\n") != std::string::npos)
            fail("Invalid GCC runtime version: " + version);
        root = (compilers.empty() ? system.parent_path() / "compilers" : compilers) /
               ("gcc-" + version) / "gcc";
    } else {
        root = selection;
        if (!root.is_absolute())
            fail("GCC runtime must be auto, system, gcc@VERSION or an absolute prefix");
    }
    if (!regular(root / "bin/gcc") && regular(root / "gcc/bin/gcc")) root /= "gcc";
    root = full_path(root);
    if (root.string().find_first_of(" \t\r\n") != std::string::npos)
        fail("GCC runtime prefix cannot contain whitespace");
    return root;
}

fs::path resolve_gcc_runtime(const std::string& selection, const fs::path& system,
                             const fs::path& fallback, const fs::path& compilers) {
    const auto root = gcc_runtime_prefix(selection, system, compilers, fallback);
    if (!regular(root / "bin/gcc") || !regular(root / "lib64/libstdc++.so.6") ||
        !regular(root / "lib64/libgcc_s.so.1"))
        fail("GCC runtime is not an installed complete compiler: " + root.string());
    const auto native = read_runtime_elf(runtime_loader(system), true);
    for (const auto name : {"libstdc++.so.6", "libgcc_s.so.1"}) {
        const auto library = read_runtime_elf(root / "lib64" / name, true);
        if (!library.elf || library.elf_class != native.elf_class ||
            library.machine != native.machine)
            fail("GCC runtime architecture mismatch: " + root.string());
    }
    return root;
}

void install_compiler_wrappers(const std::string& kind, const fs::path& compiler_path,
                               const fs::path& system_path, const fs::path& default_runtime,
                               const std::vector<fs::path>& libraries) {
    const auto compiler = full_path(compiler_path), system = full_path(system_path);
    const auto bin = compiler / "bin", file = bin / descriptor;
    const int lock = open((bin / ".kez-compiler.lock").c_str(), O_CREAT | O_RDWR, 0600);
    if (lock < 0 || flock(lock, LOCK_EX)) fail("Cannot lock compiler launcher installation");
    auto runtime = default_runtime.empty() ? system : full_path(default_runtime);
    if (regular(file)) {
        std::vector<fs::path> ignored;
        const auto previous = load(file, ignored);
        if (previous.kind != kind || previous.system != system)
            fail("Compiler installation identity changed: " + compiler.string());
        runtime = previous.cxx_runtime;
    }
    const auto tools =
        kind == "cuda" ? std::vector<std::string> {"nvcc"} : native_compiler_drivers(kind, true);
    // Snapshot raw targets before replacing any symlinks: clang++, clang and
    // AOCC flang can all refer to the same original executable.
    std::map<std::string, fs::path> raw;
    std::map<std::string, std::string> aliases;
    std::error_code error;
    for (const auto& name : tools) {
        const auto public_path = bin / name;
        if (!regular(public_path) || launcher(public_path)) continue;
        const auto target = full_path(public_path);
        const auto backup = bin / (".kez-real-" + name);
        fs::copy_file(target, backup.string() + ".tmp-" + std::to_string(getpid()),
                      fs::copy_options::overwrite_existing, error);
        if (!error) fs::rename(backup.string() + ".tmp-" + std::to_string(getpid()), backup, error);
        if (error) fail("Cannot preserve compiler executable: " + error.message());
        raw.emplace(name, target);
    }
    if (!raw.empty()) {
        fs::directory_iterator iterator(bin, error), end;
        for (; !error && iterator != end; iterator.increment(error)) {
            const auto alias = iterator->path();
            const auto name  = alias.filename().string();
            if (name.empty() || name.front() == '.' ||
                std::find(tools.begin(), tools.end(), name) != tools.end() || !regular(alias))
                continue;
            for (const auto& [driver, target] : raw) {
                if (fs::equivalent(alias, target, error)) {
                    aliases.emplace(name, driver);
                    break;
                }
                error.clear();
            }
        }
    }
    if (error) fail("Cannot inspect compiler aliases: " + error.message());
    std::string contents = "format=1\nkind=" + kind +
                           "\nsystem=" + system.lexically_relative(compiler).generic_string() +
                           "\nruntime=" + runtime.lexically_relative(compiler).generic_string() +
                           '\n';
    for (const auto& library : libraries)
        contents += "library=" + library.lexically_relative(compiler).generic_string() + '\n';
    put(file, contents);
    const auto shell   = system / "bin/sh";
    const auto shebang = regular(shell) ? "#!" + shell.string() + '\n' : "#!/bin/sh\n";
    if (shebang.size() > 255) fail("Compiler launcher interpreter path exceeds Linux limit");
    for (const auto& name : tools) {
        if (!regular(bin / (".kez-real-" + name))) continue;
        const std::string script =
            shebang + marker +
            "kez_bin=${0%/*}\n"
            "if [ ! -f \"$kez_bin/.kez-compiler.conf\" ]; then\n"
            "  kez_driver=$(readlink -f -- \"$0\") || exit 1\n"
            "  kez_bin=${kez_driver%/*}\n"
            "fi\n"
            "kez_system=\"$kez_bin/" +
            system.lexically_relative(bin).generic_string() +
            "\"\n"
            "kez_helper=${KEZ_COMPILER_HELPER:-${KEZ_HOME:+$KEZ_HOME/bin/kez_runtime}}\n"
            "[ -x \"$kez_helper\" ] || kez_helper=\"$kez_system/bin/kez_runtime\"\n"
            "[ -x \"$kez_helper\" ] || kez_helper=\"$kez_system/.bootstrap/kez_runtime\"\n"
            "exec \"$kez_helper\" compiler-driver \"$kez_bin/" +
            descriptor + "\" " + quote(name) + " \"$0\" \"$@\"\n";
        put(bin / name, script, 0755);
    }
    // Versioned and target-prefixed aliases must not expose an unwrapped copy.
    // Preserve their names for the driver's own language/personality dispatch.
    for (const auto& [alias, driver] : aliases) {
        fs::remove(bin / alias, error);
        if (!error) fs::create_symlink(driver, bin / alias, error);
        if (error) fail("Cannot redirect compiler alias: " + error.message());
    }
    close(lock);
}

int run_compiler_wrapper_cli(const std::vector<std::string>& arguments) {
    if (arguments.empty() || arguments[0] != "compiler-driver") return -1;
    if (arguments.size() < 4)
        fail("Compiler launcher requires a descriptor, driver and public path");
    std::vector<fs::path> libraries;
    const auto value   = load(fs::path(arguments[1]), libraries);
    const auto& driver = arguments[2];
    if (fs::path(driver).filename() != driver || driver.empty())
        fail("Invalid compiler driver name");
    const auto real = value.compiler / "bin" / (".kez-real-" + driver);
    std::error_code error;
    fs::path public_path = fs::absolute(arguments[3], error);
    if (error) fail("Cannot resolve compiler invocation: " + error.message());
    // NVCC and other SDK drivers locate resources relative to argv[0]. An
    // external symlink must use the installed entry point for that discovery.
    if (public_path.parent_path().lexically_normal() != value.compiler / "bin" &&
        full_path(public_path.parent_path()) != value.compiler / "bin")
        public_path = value.compiler / "bin" / driver;
    std::vector<std::string> options;
    std::string selected = environment("KEZ_CXX_RUNTIME");
    for (std::size_t i = 4; i < arguments.size(); ++i) {
        if (arguments[i] == "--kez-gcc-runtime") {
            if (++i == arguments.size()) fail("Missing --kez-gcc-runtime value");
            selected = arguments[i];
            if (selected.empty()) fail("Empty --kez-gcc-runtime value");
        } else if (arguments[i].rfind("--kez-gcc-runtime=", 0) == 0) {
            selected = arguments[i].substr(18);
            if (selected.empty()) fail("Empty --kez-gcc-runtime value");
        } else
            options.push_back(arguments[i]);
    }
    const auto runtime = resolve_gcc_runtime(selected, value.system, value.cxx_runtime);
    if (setenv("KEZ_CXX_RUNTIME", runtime.c_str(), 1)) fail("Cannot select GNU runtime");
    if (value.kind != "clang" && value.kind != "intel") {
        // These drivers classify link phases in their native specs/rc/profile.
        // Only GCC's bare verbose query needs interception, including @files.
        if (value.kind == "gnu" && options.size() == 1) {
            bool verbose = options[0] == "-v";
            if (!options[0].empty() && options[0][0] == '@') {
                std::vector<std::string> expanded;
                expand(options, expanded);
                verbose = expanded.size() == 1 && expanded[0] == "-v";
            }
            if (verbose) options.push_back("--version");
        }
        execute(real, public_path, options);
    }
    std::vector<std::string> expanded;
    expand(options, expanded);
    if (query(expanded)) {
        execute(real, public_path, options);
    }
    if (final_link(expanded)) {
        std::vector<std::string> flags = {"-L" + (runtime / "lib64").string()};
        const bool static_link =
            std::find(expanded.begin(), expanded.end(), "-static") != expanded.end() ||
            std::find(expanded.begin(), expanded.end(), "-static-pie") != expanded.end();
        if (!static_link) {
            flags.push_back("-Wl,--dynamic-linker," + runtime_loader(value.system).string());
            flags.push_back("-Wl,--disable-new-dtags,-z,nodefaultlib");
            for (const auto path : {"$ORIGIN", "$ORIGIN/../lib", "$ORIGIN/../lib64"})
                flags.push_back("-Wl,-rpath," + std::string(path));
            for (const auto& path :
                 {runtime / "lib64", value.system / "lib", value.system / "lib64"})
                flags.push_back("-Wl,-rpath," + path.string());
            for (const auto& path : libraries) flags.push_back("-Wl,-rpath," + path.string());
        }
        flags.insert(flags.end(), options.begin(), options.end());
        options = std::move(flags);
    }
    execute(real, public_path, options);
}
