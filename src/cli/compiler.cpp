#include <algorithm>
#include <cli/cli_utils.hpp>
#include <cli/compiler.hpp>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <runtime/compatibility.hpp>
#include <runtime/compiler.hpp>
#include <runtime/compiler_wrapper.hpp>
#include <runtime/native_compiler.hpp>
#include <uconf_parser/user_config_parser.hpp>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>
#include <utils/file_utils.hpp>

namespace fs = std::filesystem;
namespace {
    std::pair<fs::path, std::string> find_compiler(const fs::path& environment) {
        std::vector<fs::path> pending = {environment};
        std::error_code error;
        for (unsigned int depth = 0; depth < 5; ++depth) {
            std::vector<fs::path> next;
            std::sort(pending.begin(), pending.end());
            for (const auto& root : pending) {
                for (const auto& candidate : std::vector<std::pair<std::string, std::string>> {
                         {"nvc", "nvhpc"}, {"icx", "intel"}, {"gcc", "gnu"}, {"clang", "clang"}})
                    if (fs::is_regular_file(root / "bin" / candidate.first, error))
                        return {root, candidate.second};
                fs::directory_iterator iterator(root, error), end;
                if (error) continue;
                for (; iterator != end; iterator.increment(error)) {
                    if (error) break;
                    const auto name = iterator->path().filename().string();
                    if (name.empty() || name[0] == '.' || name == "lib" || name == "lib64" ||
                        name == "include" || name == "logs" || name == "share")
                        continue;
                    if (iterator->is_directory(error) &&
                        (!iterator->is_symlink(error) || name == "latest"))
                        next.push_back(iterator->path());
                }
            }
            pending = std::move(next);
        }
        ERROR("No compiler drivers found under " + environment.string());
        exit(EXIT_FAILURE);
    }

    CompilerEnvironment configuration(const fs::path& environment, const std::string& name) {
        const auto settings         = load_user_config_parser_settings(environment);
        const auto [compiler, kind] = find_compiler(environment);
        CompilerEnvironment profile;
        profile.system = profile.cxx_runtime = settings.system_prefix;
        profile.compiler                     = compiler;
        profile.kind                         = kind;
        if (kind == "gnu")
            profile.cxx_runtime = compiler;
        else {
            const auto package = kind == "intel"               ? "intel-oneapi-compilers"
                                 : kind == "nvhpc"             ? "nvhpc-compilers"
                                 : name.rfind("aocc-", 0) == 0 ? "aocc"
                                                               : "llvm";
            const auto parent  = kind == "intel"   ? "intel-oneapi"
                                 : kind == "nvhpc" ? "nvhpc"
                                                   : package;
            const auto stem    = std::string(parent) + '-';
            const auto version = name.rfind(stem, 0) == 0 ? name.substr(stem.size()) : "latest";
            const auto runtime = installed_compiler_runtime(package, version, settings);
            if (!runtime.empty()) profile.cxx_runtime = runtime;
        }
        return profile;
    }
    void save_variables(const std::map<std::string, std::string>& values,
                        const std::string& scope) {
        std::string names;
        for (const auto& entry : values) {
            const auto& variable = entry.first;
            if (!names.empty()) names += ' ';
            names += variable;
            const auto previous = scope + "_PREVIOUS_" + variable;
            std::cout << "if [[ ${" << variable << "+x} ]]; then export " << previous << "=\"${"
                      << variable << "}\"; export " << previous << "_SET=1; else unset " << previous
                      << "; export " << previous << "_SET=0; fi; ";
        }
        std::cout << "export " << scope << "_SAVED_KEYS=" << shell_single_quote(names) << "; ";
    }

    void restore_variables(const std::string& scope) {
        std::cout << "for kez_saved_key in ${" << scope
                  << "_SAVED_KEYS:-}; do "
                     "kez_saved_value="
                  << scope
                  << "_PREVIOUS_$kez_saved_key; "
                     "kez_saved_set=${kez_saved_value}_SET; "
                     "if [[ ${!kez_saved_set:-0} == 1 ]]; then export "
                     "\"$kez_saved_key=${!kez_saved_value}\"; "
                     "else unset \"$kez_saved_key\"; fi; unset \"$kez_saved_value\" "
                     "\"$kez_saved_set\"; done; "
                     "unset "
                  << scope << "_SAVED_KEYS kez_saved_key kez_saved_value kez_saved_set;\n";
    }

    /** @brief Remove a deeply nested native bin directory before restoring bindings. */
    void remove_native_bin(const std::string& prefix_variable) {
        std::cout
            << "if [[ -n ${" << prefix_variable << ":-} ]]; then "
            << "kez_native_remove=\"${" << prefix_variable
            << ":-}/bin\"; kez_native_path=''; kez_native_ifs=$IFS; IFS=:; "
               "for kez_native_entry in $PATH; do "
               "if [[ $kez_native_entry != \"$kez_native_remove\" ]]; then "
               "kez_native_path=\"${kez_native_path:+$kez_native_path:}$kez_native_entry\"; "
               "fi; done; IFS=$kez_native_ifs; export PATH=$kez_native_path; "
               "unset kez_native_remove kez_native_path kez_native_ifs kez_native_entry; fi;\n";
    }
}  // namespace

void emit_compiler_activation(const fs::path& environment, const std::string& name,
                              const std::string& gcc_runtime) {
    const auto system = get_env_var_noerr("KEZ_SYSTEM");
    if (system.empty() || !fs_regular_file(fs::path(system) / "bin/gcc")) return;
    auto selection     = configuration(environment, name);
    const auto runtime = resolve_gcc_runtime(gcc_runtime, selection.system, selection.cxx_runtime,
                                             configured_work_path("compilers"));
    configure_native_compiler(selection.kind, selection.compiler, selection.system,
                              selection.cxx_runtime);
    selection.cxx_runtime = runtime;
    const auto values     = compiler_environment_values(selection);
    save_variables(values, "KEZ_COMPILER");
    emit_compiler_environment(values, selection.compiler / "bin");
}

void emit_compiler_deactivation() {
    remove_native_bin("KEZ_COMPILER_PREFIX");
    restore_variables("KEZ_COMPILER");
}

void emit_vendor_activation(const fs::path& environment) {
    auto values = vendor_environment_values(environment);
    if (values.count("CUDACXX")) configure_native_cuda(environment, get_env_var("KEZ_SYSTEM"));
    values["KEZ_VENDOR_PREFIX"] = environment.string();
    save_variables(values, "KEZ_VENDOR");
    emit_compiler_environment(values, environment / "bin");
}

void emit_vendor_deactivation() { restore_variables("KEZ_VENDOR"); }

void emit_mpi_activation(const fs::path& environment) {
    const auto system = get_env_var_noerr("KEZ_SYSTEM");
    if (system.empty() || !fs_regular_file(fs::path(system) / "bin/gcc")) return;
    fs::path prefix;
    if (fs_regular_file(environment / "bin/mpicc"))
        prefix = environment;
    else {
        std::error_code error;
        fs::directory_iterator iterator(environment, error), end;
        for (; !error && iterator != end; iterator.increment(error)) {
            if (fs_regular_file(iterator->path() / "bin/mpicc")) {
                if (!prefix.empty()) {
                    ERROR("Ambiguous MPI installations under " + environment.string());
                    exit(EXIT_FAILURE);
                }
                prefix = iterator->path();
            }
        }
        if (error) {
            ERROR("Cannot inspect MPI environment: " + error.message());
            exit(EXIT_FAILURE);
        }
    }
    if (prefix.empty()) {
        ERROR("No MPI compiler wrappers found under " + environment.string());
        exit(EXIT_FAILURE);
    }
    const auto recorded = recorded_cxx_runtime(environment);
    if (!recorded.empty()) {
        const auto settings = load_user_config_parser_settings(environment);
        runtime_profile_identity(environment, settings.system_prefix, recorded, false);
    }
    const auto values = mpi_environment_values(prefix);
    save_variables(values, "KEZ_MPI");
    emit_compiler_environment(values, prefix / "bin");
}

void emit_mpi_deactivation() {
    remove_native_bin("KEZ_MPI_PREFIX");
    restore_variables("KEZ_MPI");
}
