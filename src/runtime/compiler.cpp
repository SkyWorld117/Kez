/** @file compiler.cpp
 * @brief Native compiler selection and shell bindings.
 */
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <runtime/compiler.hpp>
#include <runtime/compiler_wrapper.hpp>
#include <runtime/native_compiler.hpp>
#include <utils/colored_io.hpp>

namespace fs = std::filesystem;
namespace {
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

    std::string quote(const std::string& value) {
        std::string result = "'";
        for (char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
        return result + '\'';
    }

    std::string environment(const std::string& name) {
        const auto value = std::getenv(name.c_str());
        return value ? value : "";
    }
}  // namespace

std::map<std::string, std::string> compiler_environment_values(CompilerEnvironment value) {
    value.system      = full_path(value.system);
    value.compiler    = full_path(value.compiler.empty() ? value.system : value.compiler);
    value.cxx_runtime = full_path(value.cxx_runtime.empty() ? value.system : value.cxx_runtime);
    const auto tools  = native_compiler_drivers(value.kind);
    std::map<std::string, std::string> result = {{"KEZ_SYSTEM", value.system.string()},
                                                 {"KEZ_COMPILER_PREFIX", value.compiler.string()},
                                                 {"KEZ_COMPILER_KIND", value.kind},
                                                 {"KEZ_CXX_RUNTIME", value.cxx_runtime.string()}};
    const std::vector<std::string> standard   = {"CC", "CXX", "FC"};
    for (unsigned i = 0; i < tools.size(); ++i) {
        // Preserve the executable alias: AOCC's flang dispatches through argv[0].
        const auto driver   = value.compiler / "bin" / tools[i];
        result[standard[i]] = regular(driver) ? driver.string() : "";
    }
    return result;
}

std::map<std::string, std::string> mpi_environment_values(const fs::path& prefix) {
    std::map<std::string, std::string> values = {{"KEZ_MPI_PREFIX", full_path(prefix).string()}};
    const std::vector<std::vector<std::string>> candidates = {
        {"mpicc"}, {"mpicxx", "mpic++"}, {"mpifort", "mpif90", "mpif77"}};
    const std::vector<std::string> standard = {"MPICC", "MPICXX", "MPIFC"};
    bool available                          = false;
    for (unsigned i = 0; i < candidates.size(); ++i) {
        values[standard[i]] = "";
        for (const auto& name : candidates[i])
            if (regular(prefix / "bin" / name)) {
                values[standard[i]] = (prefix / "bin" / name).string();
                available           = true;
                break;
            }
    }
    if (!available) fail("No MPI compiler drivers found under " + prefix.string());
    return values;
}

std::map<std::string, std::string> vendor_environment_values(const fs::path& prefix) {
    if (!regular(prefix / "bin/nvcc")) return {};
    return {{"CUDA_HOME", prefix.string()},
            {"CUDAToolkit_ROOT", prefix.string()},
            {"CUDACXX", (prefix / "bin/nvcc").string()},
            {"CUDAHOSTCXX", ""}};
}

void emit_compiler_environment(const std::map<std::string, std::string>& values,
                               const fs::path& bin_directory) {
    std::cout << "kez_native_bin=" << quote(bin_directory.string())
              << "; kez_native_path=''; kez_native_ifs=$IFS; IFS=:; "
                 "for kez_native_entry in $PATH; do if [[ $kez_native_entry != "
                 "\"$kez_native_bin\" ]]; then "
                 "kez_native_path=\"${kez_native_path:+$kez_native_path:}$kez_native_entry\"; "
                 "fi; done; IFS=$kez_native_ifs; "
                 "export PATH=\"$kez_native_bin${kez_native_path:+:$kez_native_path}\"; unset "
                 "kez_native_bin kez_native_path kez_native_ifs kez_native_entry; ";
    for (const auto& entry : values) {
        if (entry.second.empty())
            std::cout << "unset " << entry.first << "; ";
        else
            std::cout << "export " << entry.first << '=' << quote(entry.second) << "; ";
    }
    std::cout << '\n';
    const fs::path vendor = environment("KEZ_VENDOR_PREFIX");
    if (values.count("CC") && !vendor.empty() && regular(vendor / "bin/nvcc"))
        emit_compiler_environment({}, vendor / "bin");
}

int run_compiler_cli(const std::vector<std::string>& arguments) {
    const auto wrapper = run_compiler_wrapper_cli(arguments);
    if (wrapper >= 0) return wrapper;
    if (arguments.empty()) return -1;
    if (arguments[0] == "configure-cuda" || arguments[0] == "configure-gnu") {
        if (arguments.size() != 4 || arguments[2] != "--system")
            fail("Usage: " + arguments[0] + " <prefix> --system <private-system>");
        if (arguments[0] == "configure-cuda")
            configure_native_cuda(arguments[1], arguments[3]);
        else
            configure_native_gnu(arguments[1], arguments[3]);
        return 0;
    }
    const bool configure = arguments[0] == "configure-compiler";
    if (!configure && arguments[0] != "compiler-env") return -1;
    if (configure && (arguments.size() < 2 || arguments[1].empty() || arguments[1][0] == '-'))
        fail("Usage: configure-compiler <prefix> --system <private-system> --compiler-kind KIND");
    CompilerEnvironment value;
    value.system = environment("KEZ_SYSTEM");
    if (configure) value.compiler = arguments[1];
    for (std::size_t i = configure ? 2 : 1; i < arguments.size(); i += 2) {
        if (i + 1 == arguments.size()) fail("Missing compiler configuration option value");
        const auto& key = arguments[i];
        const auto& arg = arguments[i + 1];
        if (key == "--system")
            value.system = arg;
        else if (key == "--compiler-prefix" && !configure)
            value.compiler = arg;
        else if (key == "--compiler-kind")
            value.kind = arg;
        else if (key == "--cxx-runtime-root")
            value.cxx_runtime = arg;
        else
            fail("Unknown compiler configuration option: " + key);
    }
    if (value.compiler.empty()) value.compiler = value.system;
    if (!value.cxx_runtime.empty())
        value.cxx_runtime = resolve_gcc_runtime(value.cxx_runtime.string(), value.system);
    configure_native_compiler(value.kind, value.compiler, value.system, value.cxx_runtime);
    if (!configure)
        emit_compiler_environment(compiler_environment_values(value), value.compiler / "bin");
    return 0;
}
