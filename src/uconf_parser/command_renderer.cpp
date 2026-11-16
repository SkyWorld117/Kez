/**
 * @file command_renderer.cpp
 * @brief Rendering of resolved package build configurations into shell commands.
 */

#include <algorithm>
#include <cstdlib>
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

        std::vector<std::pair<std::string, std::optional<std::string>>> previous_values;
        for (const EnvironmentVariable& variable : configuration.environment) {
            const auto parsed = context.environment_values.find(&variable);
            if (parsed == context.environment_values.end() || parsed->second.empty()) {
                continue;
            }
            const char* previous = std::getenv(variable.name.c_str());
            previous_values.emplace_back(variable.name, previous == nullptr
                                                            ? std::nullopt
                                                            : std::optional<std::string>(previous));
            commands.push_back("export " + variable.name + "=" +
                               shell_double_quote(resolve_parser_scalar(parsed->second, context)));
        }
        commands.push_back(resolved_command);
        for (const auto& [name, previous] : previous_values) {
            if (!previous.has_value()) {
                commands.push_back("unset " + name);
            } else {
                commands.push_back("export " + name + "=" + shell_single_quote(*previous));
            }
        }
    }

    void append_patch_commands(const ParsedUserPackage& package,
                               std::vector<std::string>& commands) {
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
            if (!yaml_boolean(patch["enabled"], "patch enabled value")) {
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
            commands.push_back("if [[ -e .git ]]; then git apply " + quoted_path +
                               "; else patch --batch --forward -p1 --input=" + quoted_path +
                               "; fi");
        }
    }

}  // namespace

std::vector<std::string> generate_package_commands(const ParsedUserPackage& package,
                                                   UserConfigParserContext& context) {
    std::vector<std::string> commands;
    context.current_package = package.requested_name;
    if (package.database_config->toolchain() == Toolchain::Python) {
        const std::filesystem::path prefix = parser_package_prefix(package.requested_name, context);
        commands.push_back("mkdir -p " + shell_single_quote(prefix.string()));
        return commands;
    }
    if (!package.database_config->build.has_value() || !package.transformed_build.has_value()) {
        return commands;
    }
    const Build& recipe_build = *package.database_config->build;
    if (!recipe_build.preprocessing.has_value() && !recipe_build.postprocessing.has_value() &&
        !recipe_build.configurations.has_value() && recipe_build.stages.empty()) {
        return commands;
    }
    if ((package.database_config->type == PackageType::Compiler ||
         package.database_config->type == PackageType::MPI) &&
        !parser_is_install_target(package.requested_name, context)) {
        return commands;
    }
    if (package.database_config->type == PackageType::Vendor) {
        const std::filesystem::path prefix = parser_package_prefix(package.requested_name, context);
        if (std::filesystem::exists(prefix)) {
            return commands;
        }
        commands.push_back("mkdir -p " + shell_single_quote(prefix.string()));
    }

    append_source_commands(package, context, commands);
    append_patch_commands(package, commands);

    const Build& build = *package.transformed_build;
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
        const std::filesystem::path archive_helper =
            context.settings.kez_home / "tools" / "drop_libtool_archives.sh";
        commands.push_back("bash " + shell_single_quote(archive_helper.string()) + " " +
                           shell_single_quote(archive_prefix.string()));
    }
    return commands;
}
