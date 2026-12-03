/**
 * @file command_renderer.cpp
 * @brief Rendering of resolved package build configurations into shell commands.
 */

#include <algorithm>
#include <database/patch_rules.hpp>
#include <filesystem>
#include <optional>
#include <string>
#include <uconf_parser/parser_internal.hpp>
#include <utility>
#include <utils/bash_utils.hpp>
#include <utils/string_utils.hpp>
#include <utils/yaml_utils.hpp>
#include <vector>

namespace {

    std::string option_name(const std::string& name, Toolchain toolchain) {
        if (toolchain == Toolchain::Autotools) {
            if (name.rfind("--", 0) == 0 || name.rfind('-', 0) == 0 || is_shell_assignment(name)) {
                return name;
            }
            return "--" + name;
        }
        if (toolchain == Toolchain::CMake || toolchain == Toolchain::Meson) {
            return name.rfind('-', 0) == 0 ? name : "-D" + name;
        }
        return name;
    }

    std::string render_option(const BuildOption& option, const ParsedOptionState& state,
                              Toolchain toolchain, UserConfigParserContext& context) {
        const std::string format = state.enabled ? option.enabled_format.value_or(option.name)
                                                 : option.disabled_format.value_or("");
        if (format.empty()) {
            return {};
        }

        std::string result      = option_name(format, toolchain);
        const std::string value = resolve_parser_scalar(
            state.enabled ? state.enabled_value : state.disabled_value, context);
        if (!value.empty()) {
            result += "=" + shell_double_quote(value);
        }
        return result;
    }

    std::string render_configuration_options(const BuildConfiguration& configuration,
                                             Toolchain toolchain,
                                             UserConfigParserContext& context) {
        std::vector<std::string> options;
        for (const BuildOption& option : configuration.options) {
            const auto parsed = context.option_values.find(&option);
            if (parsed == context.option_values.end()) {
                user_config_error("internal option state is missing for '" + option.name + "'");
            }
            const std::string rendered = render_option(option, parsed->second, toolchain, context);
            if (!rendered.empty()) {
                options.push_back(rendered);
            }
        }
        return join(options);
    }

    /** @brief Check declared Fortran module interfaces with this configuration's driver. */
    void append_fortran_check(const BuildConfiguration& configuration,
                              UserConfigParserContext& context,
                              std::vector<std::string>& commands) {
        const auto package = parser_package_config(context, context.current_package);
        if (!find_property(*package, "fortran_modules")) return;
        std::string compiler;
        for (const auto& option : configuration.options) {
            if (option.name != "fortran-compiler") continue;
            const auto state = context.option_values.find(&option);
            if (state != context.option_values.end())
                compiler = resolve_parser_scalar(get_selected_option_value(state->second), context);
        }
        if (compiler.empty()) return;
        const auto modules =
            resolve_parser_scalar("${" + context.current_package + ".fortran_modules}", context);
        if (modules.empty()) return;
        std::string command =
            shell_single_quote((context.settings.kez_home / "bin/kez_runtime").string()) +
            " check-fortran " + shell_single_quote(compiler);
        for (const auto& module : split(modules, ';')) {
            if (trim(module).empty())
                user_config_error("fortran_modules contains an empty module path");
            command += " --module " + shell_single_quote(trim(module));
        }
        commands.push_back(std::move(command));
    }

    void append_configuration_commands(const BuildConfiguration& configuration, Toolchain toolchain,
                                       const std::string& command, UserConfigParserContext& context,
                                       std::vector<std::string>& commands) {
        std::string resolved_command = resolve_parser_scalar(command, context);
        const std::string options = render_configuration_options(configuration, toolchain, context);
        if (!options.empty()) {
            resolved_command += (resolved_command.empty() ? "" : " ") + options;
        }
        if (resolved_command.empty()) {
            return;
        }

        // Capture the worker's current environment, after interactive toolchain
        // cleanup and preprocessing, rather than the CLI's inherited values.
        std::vector<std::pair<std::string, std::string>> saved_values;
        for (const EnvironmentVariable& variable : configuration.environment) {
            const auto parsed = context.environment_values.find(&variable);
            if (parsed == context.environment_values.end() || parsed->second.empty()) continue;
            const auto saved = "kez_build_saved_" + std::to_string(commands.size());
            saved_values.emplace_back(variable.name, saved);
            commands.push_back("if [[ ${" + variable.name + "+x} ]]; then " + saved + "=\"${" +
                               variable.name + "}\"; " + saved + "_set=1; else " + saved +
                               "_set=0; fi; export " + variable.name + "=" +
                               shell_double_quote(resolve_parser_scalar(parsed->second, context)));
        }
        append_fortran_check(configuration, context, commands);
        commands.push_back(resolved_command);
        for (const auto& [name, saved] : saved_values) {
            commands.push_back("if [[ $" + saved + "_set == 1 ]]; then export " + name + "=\"${" +
                               saved + "}\"; else unset " + name + "; fi; unset " + saved + ' ' +
                               saved + "_set");
        }
    }

    /**
     * @brief Render user-selected patches against sources or an installed vendor tree.
     *
     * Conditional defaults were resolved when generating the user configuration;
     * only its editable booleans govern application here. Installed dependencies
     * use an idempotent helper because several environments can share a vendor.
     * Explicit vendor rebuilds also reverse disabled patches, since proprietary
     * installers may preserve already installed headers.
     */
    void append_patch_commands(const ParsedUserPackage& package, UserConfigParserContext& context,
                               std::vector<std::string>& commands, bool installed = false) {
        if (!yaml_has(package.user_config, "patches")) {
            return;
        }
        const YAML::Node patches = package.user_config["patches"];
        if (!patches.IsSequence()) {
            user_config_error("package patches must be a sequence");
        }
        const std::vector<PatchRule> rules =
            load_patch_rules(package.database_config->recipe_path.parent_path());
        for (const YAML::Node& patch : patches) {
            if (!patch.IsMap() || !yaml_has(patch, "name") || !yaml_has(patch, "enabled")) {
                user_config_error("patch entries must contain name and enabled fields");
            }
            const bool enabled = yaml_boolean(patch["enabled"], "patch enabled value");
            if (!enabled &&
                (!installed || !parser_is_install_target(package.requested_name, context))) {
                continue;
            }
            const std::string name = yaml_scalar(patch["name"], "patch name");
            if (name.empty() || name == "." || name == ".." ||
                std::filesystem::path(name).filename() != name) {
                user_config_error("invalid patch name '" + name + "'");
            }
            const auto rule =
                std::find_if(rules.begin(), rules.end(),
                             [&name](const PatchRule& item) { return item.name == name; });
            if (rule == rules.end()) {
                user_config_error(
                    "patch '" + name + "' is not declared in " +
                    (package_patch_directory(*package.database_config) / "_rules.yaml").string());
            }
            const std::filesystem::path path =
                package_patch_directory(*package.database_config) / name;
            if (!std::filesystem::is_regular_file(path)) {
                user_config_error("patch file does not exist: " + path.string());
            }
            const std::string quoted_path = shell_single_quote(path.string());
            if (installed) {
                commands.push_back(
                    "bash " +
                    shell_single_quote(
                        (context.settings.kez_home / "tools/apply_vendor_patch.sh").string()) +
                    " " +
                    shell_single_quote(parser_package_prefix(package.requested_name, context)) +
                    " " + quoted_path + (enabled ? "" : " --reverse"));
            } else {
                commands.push_back("if [[ -e .git ]]; then git apply " + quoted_path +
                                   "; else patch --batch --forward -p1 --input=" + quoted_path +
                                   "; fi");
            }
        }
    }

    /** @brief Enforce private runtime paths and audit the installed ELF closure. */
    void append_runtime_finalization(const ParsedUserPackage& package,
                                     UserConfigParserContext& context,
                                     std::vector<std::string>& commands) {
        if (!context.settings.finalize_runtime ||
            package.database_config->type == PackageType::External ||
            package.database_config->type == PackageType::System) {
            return;
        }
        const auto& settings = context.settings;
        if (package.database_config->name == "cuda") {
            commands.push_back(
                shell_single_quote((settings.kez_home / "bin/kez_runtime").string()) +
                " configure-cuda " +
                shell_single_quote(parser_package_prefix(package.requested_name, context)) +
                " --system " + shell_single_quote(settings.system_prefix.string()));
        }
        bool vendor = package.database_config->type == PackageType::Vendor;
        if (const auto policy = find_property(*package.database_config, "runtime_policy")) {
            const auto value = std::get_if<std::string>(&policy->data);
            if (!value || *value != "vendor") user_config_error("runtime_policy must be vendor");
            vendor = true;
        }
        std::string command =
            shell_single_quote((settings.kez_home / "bin/kez_runtime").string()) + " finalize " +
            shell_single_quote(parser_package_prefix(package.requested_name, context)) +
            " --system " + shell_single_quote(settings.system_prefix.string()) +
            " --drop-libtool-archives";
        if (vendor) command += " --vendor";
        if (const auto skip = find_property(*package.database_config, "runtime_skip_foreign")) {
            const auto value = std::get_if<std::string>(&skip->data);
            if (!vendor || !value || (*value != "true" && *value != "false"))
                user_config_error("runtime_skip_foreign requires vendor policy and a boolean");
            if (*value == "true") command += " --skip-foreign";
        }
        if (package.database_config->type == PackageType::Vendor &&
            find_property(*package.database_config, "runtime_libraries") != nullptr) {
            const auto libraries = resolve_parser_scalar(
                "${" + package.requested_name + ".runtime_libraries}", context);
            for (const auto& path : split(libraries, ';'))
                if (!path.empty()) command += " --vendor-library " + shell_single_quote(path);
        }
        const auto cxx =
            package.database_config->type == PackageType::Compiler &&
                    package.database_config->name == "gcc"
                ? std::filesystem::path(parser_package_prefix(package.requested_name, context))
            : package.requested_name == context.runtime_package
                ? std::filesystem::path(parser_package_prefix(package.requested_name, context))
                : parser_cxx_runtime(context);
        std::string compiler_kind;
        std::string compiler_prefix;
        if (find_property(*package.database_config, "runtime_kind")) {
            compiler_kind =
                resolve_parser_scalar("${" + package.requested_name + ".runtime_kind}", context);
            compiler_prefix = parser_package_prefix(package.requested_name, context);
        } else if (package.database_config->name == "intel-oneapi" ||
                   package.database_config->name == "nvhpc") {
            const auto name = package.database_config->name + "-compilers";
            compiler_kind   = resolve_parser_scalar("${" + name + ".runtime_kind}", context);
            compiler_prefix = resolve_parser_scalar("${" + name + ".prefix}", context);
        }
        if (!compiler_kind.empty())
            commands.push_back(
                shell_single_quote((settings.kez_home / "bin/kez_runtime").string()) +
                " configure-compiler " + shell_single_quote(compiler_prefix) + " --system " +
                shell_single_quote(settings.system_prefix.string()) + " --compiler-kind " +
                shell_single_quote(compiler_kind) + " --cxx-runtime-root " +
                shell_single_quote(cxx.string()));
        command += " --cxx-runtime-root " + shell_single_quote(cxx.string());
        if (!vendor && package.database_config->type != PackageType::Compiler &&
            !parser_runtime_build_input(context))
            command += " --profile-root " + shell_single_quote(settings.install_prefix.string());
        const bool compiler_input = parser_runtime_build_input(context);
        const std::vector<std::filesystem::path> roots =
            compiler_input
                ? std::vector<std::filesystem::path> {context.runtime_prefix.parent_path(), cxx}
                : std::vector<std::filesystem::path> {
                      settings.install_prefix, settings.compilers_prefix, settings.mpis_prefix,
                      settings.vendors_prefix};
        for (const auto& root : roots) {
            command += " --allow-root " + shell_single_quote(root.string());
        }
        if (!compiler_input)
            command += " --import-root " + shell_single_quote(settings.vendors_prefix.string());
        for (const auto& dependency : context.packages) {
            if (compiler_input && !context.runtime_build_inputs.count(dependency.requested_name))
                continue;
            if (dependency.database_config->type == PackageType::External ||
                find_property(*dependency.database_config, "lib") == nullptr) {
                continue;
            }
            const auto directory =
                resolve_parser_scalar("${" + dependency.requested_name + ".lib}", context);
            if (!directory.empty()) {
                command += " --library-directory " + shell_single_quote(directory);
            }
        }
        // Reused MPI/compiler profiles can import site libraries without
        // repeating their full dependency graph in an application uconf.
        std::vector<std::string> external_names;
        for (const auto& entry : settings.external_packages) {
            if (compiler_input && !context.runtime_build_inputs.count(entry.first)) continue;
            if (!entry.second.prefix.empty()) external_names.push_back(entry.first);
        }
        std::sort(external_names.begin(), external_names.end());
        for (const auto& name : external_names) {
            const auto& external = settings.external_packages.at(name);
            command += " --external " + shell_single_quote(name);
            for (const char* directory : {"lib", "lib64"}) {
                command += " --external-directory " +
                           shell_single_quote(
                               (std::filesystem::path(external.prefix) / directory).string());
            }
        }
        commands.push_back(std::move(command));
    }

    /** @brief Prepare private compiler drivers before any package build commands. */
    void append_toolchain_commands(UserConfigParserContext& context,
                                   std::vector<std::string>& commands) {
        const auto& settings = context.settings;
        if (!settings.finalize_runtime) return;
        const auto helper  = shell_single_quote((settings.kez_home / "bin/kez_runtime").string());
        const auto runtime = parser_cxx_runtime(context);
        if (!parser_runtime_build_input(context))
            commands.push_back(helper + " check-profile " +
                               shell_single_quote(settings.install_prefix.string()) + " --system " +
                               shell_single_quote(settings.system_prefix.string()) +
                               " --cxx-runtime-root " + shell_single_quote(runtime.string()));
        commands.push_back("export KEZ_CXX_RUNTIME=" + shell_single_quote(runtime.string()));
    }

}  // namespace

RenderedPackageCommands generate_package_commands(const ParsedUserPackage& package,
                                                  UserConfigParserContext& context) {
    RenderedPackageCommands rendered;
    auto& commands          = rendered.commands;
    context.current_package = package.requested_name;
    // An installed compiler already owns its build prerequisites in the same
    // environment. Reusing it must not rebuild those prerequisites for a consumer.
    if (parser_runtime_build_input(context) && package.requested_name != context.runtime_package &&
        parser_gnu_compiler_installed(context.runtime_prefix))
        return rendered;
    if (package.database_config->toolchain() == Toolchain::Python) {
        const std::filesystem::path prefix = parser_package_prefix(package.requested_name, context);
        commands.push_back("mkdir -p " + shell_single_quote(prefix.string()));
        return rendered;
    }
    if (!package.database_config->build.has_value() || !package.transformed_build.has_value()) {
        return rendered;
    }
    const Build& recipe_build = *package.database_config->build;
    if (!recipe_build.preprocessing.has_value() && !recipe_build.postprocessing.has_value() &&
        !recipe_build.configurations.has_value() && recipe_build.stages.empty()) {
        return rendered;
    }
    if (package.database_config->type == PackageType::MPI &&
        !parser_is_install_target(package.requested_name, context)) {
        return rendered;
    }
    if (package.database_config->type == PackageType::Compiler &&
        !parser_is_install_target(package.requested_name, context)) {
        if (package.requested_name != context.runtime_package) return rendered;
        const auto prefix =
            std::filesystem::path(parser_package_prefix(package.requested_name, context));
        if (parser_gnu_compiler_installed(prefix)) {
            append_runtime_finalization(package, context, commands);
            return rendered;
        }
    }
    if (package.database_config->type == PackageType::Vendor) {
        const std::filesystem::path prefix = parser_package_prefix(package.requested_name, context);
        if (std::filesystem::exists(prefix) &&
            !parser_is_install_target(package.requested_name, context)) {
            append_patch_commands(package, context, commands, true);
            append_runtime_finalization(package, context, commands);
            return rendered;
        }
        commands.push_back("mkdir -p " + shell_single_quote(prefix.string()));
    }

    if (package.database_config->type != PackageType::Vendor &&
        package.database_config->type != PackageType::System)
        append_toolchain_commands(context, commands);
    rendered.source_begin = commands.size();
    append_source_commands(package, context, commands);
    rendered.source_end = commands.size();
    if (package.database_config->type != PackageType::Vendor) {
        append_patch_commands(package, context, commands);
    }

    const Build& build = *package.transformed_build;
    if (find_property(*package.database_config, "fortran_modules") &&
        !resolve_parser_scalar("${" + package.requested_name + ".fortran_modules}", context)
             .empty()) {
        const auto has_driver = [&](const BuildConfiguration& configuration) {
            return std::any_of(configuration.options.begin(), configuration.options.end(),
                               [&](const auto& option) {
                                   const auto state = context.option_values.find(&option);
                                   return option.name == "fortran-compiler" &&
                                          state != context.option_values.end() &&
                                          !get_selected_option_value(state->second).empty();
                               });
        };
        bool configured = build.configurations && has_driver(*build.configurations);
        for (const auto& stage : build.stages)
            configured = configured || (stage.configurations && has_driver(*stage.configurations));
        if (!configured)
            user_config_error("fortran_modules requires a nonempty fortran-compiler option in '" +
                              package.requested_name + "'");
    }
    if (build.preprocessing.has_value()) {
        commands.push_back(resolve_parser_scalar(*build.preprocessing, context));
    }
    if (build.configurations.has_value()) {
        const std::optional<std::string> default_command =
            package.database_config->default_configuration_command();
        if (package.database_config->toolchain() != Toolchain::None ||
            build.configurations->command.has_value()) {
            append_configuration_commands(
                *build.configurations, package.database_config->toolchain(),
                build.configurations->command.value_or(default_command.value_or("")), context,
                commands);
        }
    }
    for (const BuildStage& stage : build.stages) {
        BuildStage resolved_stage = stage;
        if (resolved_stage.target.has_value()) {
            resolved_stage.target = resolve_parser_scalar(*resolved_stage.target, context);
        }
        const std::optional<std::string> default_command =
            package.database_config->default_stage_command(resolved_stage,
                                                           context.settings.parallel_jobs);
        const std::string command =
            stage.configurations.has_value() && stage.configurations->command.has_value()
                ? *stage.configurations->command
                : default_command.value_or("");
        if (stage.configurations.has_value()) {
            if (package.database_config->toolchain() != Toolchain::None ||
                stage.configurations->command.has_value()) {
                append_configuration_commands(*stage.configurations, Toolchain::None, command,
                                              context, commands);
            }
        } else if (!command.empty()) {
            commands.push_back(resolve_parser_scalar(command, context));
        }
    }
    if (build.postprocessing.has_value()) {
        commands.push_back(resolve_parser_scalar(*build.postprocessing, context));
    }
    if (package.database_config->type == PackageType::Vendor) {
        append_patch_commands(package, context, commands, true);
    }

    // Drop the libtool archives from the freshly installed prefix. libtool
    // resolves -lfoo to foo.la in preference to foo.so and splices that
    // archive's dependency_libs onto every downstream link line, which fills
    // DT_NEEDED and RPATH with libraries the consumer never references. This
    // runs for every package that builds anything, as Spack's autotools
    // builder does by default, so that a dependency cannot contaminate
    // whatever links it later. A package that contributes no commands is left
    // alone, so that cleaning up can never add a package to the plan.
    if (!commands.empty()) {
        const std::filesystem::path archive_prefix =
            parser_package_prefix(package.requested_name, context);
        if (context.settings.finalize_runtime) {
            append_runtime_finalization(package, context, commands);
        } else {
            commands.push_back(
                shell_single_quote((context.settings.kez_home / "bin/kez_runtime").string()) +
                " drop-libtool " + shell_single_quote(archive_prefix.string()));
        }
    }
    return rendered;
}
