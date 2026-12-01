/**
 * @file user_config_parser.cpp
 * @brief User-config validation, indexing, settings loading, and parse orchestration.
 */

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdlib>
#include <database/patch_rules.hpp>
#include <dependency_resolver/toposort.hpp>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <uconf_generator/config_transformer.hpp>
#include <uconf_parser/parser_internal.hpp>
#include <uconf_parser/user_config_parser.hpp>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <utils/string_utils.hpp>
#include <utils/yaml_utils.hpp>
#include <vector>

namespace {

    /**
     * @brief Resolve a named manifest path relative to the work directory.
     *
     * @param manifest        Parsed project manifest.
     * @param work_directory  Base Kez work directory.
     * @param name            Key below @c manifest.paths.
     * @return Resolved filesystem path.
     */
    std::filesystem::path configured_path(const YAML::Node& manifest,
                                          const std::filesystem::path& work_directory,
                                          const std::string& name) {
        if (!yaml_has(manifest, "paths") || !yaml_has(manifest["paths"], name)) {
            user_config_error("manifest is missing paths." + name);
        }
        return work_directory /
               yaml_scalar(manifest["paths"][name], "manifest path '" + name + "'");
    }

    std::string optional_scalar(const YAML::Node& node, const std::string& key) {
        if (!yaml_has(node, key) || node[key].IsNull()) {
            return {};
        }
        return yaml_scalar(node[key], "setting '" + key + "'");
    }

    void index_named_user_values(const YAML::Node& sequence, const std::string& description,
                                 std::unordered_map<std::string, YAML::Node>& result) {
        if (!sequence.IsDefined() || sequence.IsNull()) {
            return;
        }
        if (!sequence.IsSequence()) {
            user_config_error(description + " must be a sequence");
        }
        result.reserve(sequence.size());
        for (const YAML::Node& candidate : sequence) {
            if (!candidate.IsMap() || !yaml_has(candidate, "name")) {
                user_config_error(description + " entries must contain a name");
            }
            result.emplace(yaml_scalar(candidate["name"], description + " name"), candidate);
        }
    }

    UserConfigurationIndex index_user_configuration(const YAML::Node& configuration) {
        UserConfigurationIndex result;
        if (yaml_has(configuration, "environment")) {
            index_named_user_values(configuration["environment"], "user environment configuration",
                                    result.environment);
        }
        if (yaml_has(configuration, "options")) {
            index_named_user_values(configuration["options"], "user option configuration",
                                    result.options);
        }
        return result;
    }

    struct UserStageNodeIndex {
        std::optional<YAML::Node> untargeted_stage;
        std::unordered_map<std::string, YAML::Node> targeted_stages;
    };

    UserStageNodeIndex index_user_stages(const YAML::Node& user_package) {
        UserStageNodeIndex result;
        if (!yaml_has(user_package, "build") || !yaml_has(user_package["build"], "stages")) {
            return result;
        }
        const YAML::Node stages = user_package["build"]["stages"];
        if (!stages.IsSequence()) {
            user_config_error("build.stages must be a sequence");
        }
        result.targeted_stages.reserve(stages.size());
        for (const YAML::Node& candidate : stages) {
            if (!candidate.IsMap()) {
                user_config_error("build.stages entries must be maps");
            }
            const YAML::Node target =
                yaml_has(candidate, "target") ? candidate["target"] : YAML::Node();
            if (!target.IsDefined() || target.IsNull()) {
                if (!result.untargeted_stage.has_value()) {
                    result.untargeted_stage = candidate;
                }
            } else if (target.IsScalar()) {
                result.targeted_stages.emplace(target.Scalar(), candidate);
            }
        }
        return result;
    }

    YAML::Node indexed_user_stage(const UserStageNodeIndex& stages, const BuildStage& stage) {
        if (!stage.target.has_value()) {
            return stages.untargeted_stage.value_or(YAML::Node());
        }
        const auto user_stage = stages.targeted_stages.find(*stage.target);
        return user_stage == stages.targeted_stages.end() ? YAML::Node() : user_stage->second;
    }

    YAML::Node user_configuration(const YAML::Node& user_node) {
        return yaml_has(user_node, "configurations") ? user_node["configurations"] : YAML::Node();
    }

    void index_user_package_configurations(ParsedUserPackage& package) {
        if (!package.transformed_build.has_value()) {
            return;
        }

        const YAML::Node user_build =
            yaml_has(package.user_config, "build") ? package.user_config["build"] : YAML::Node();
        package.build_configuration_index =
            index_user_configuration(user_configuration(user_build));

        const Build& build              = *package.transformed_build;
        const UserStageNodeIndex stages = index_user_stages(package.user_config);
        package.stage_configuration_indices.reserve(build.stages.size());
        for (const BuildStage& stage : build.stages) {
            package.stage_configuration_indices.push_back(
                index_user_configuration(user_configuration(indexed_user_stage(stages, stage))));
        }
    }

    std::string database_version(const YAML::Node& user_package) {
        if (!yaml_has(user_package, "version")) {
            return "latest";
        }
        std::string version         = yaml_scalar(user_package["version"], "package version");
        const std::size_t separator = version.find('@');
        return separator == std::string::npos ? version : version.substr(0, separator);
    }

    std::string package_compiler(const YAML::Node& user_package) {
        return yaml_has(user_package, "compiler")
                   ? yaml_scalar(user_package["compiler"], "package compiler")
                   : "system";
    }

    std::string python_distribution_requirement(const ParsedUserPackage& package) {
        if (package.database_config->toolchain() != Toolchain::Python) {
            return {};
        }
        if (!yaml_has(package.user_config, "version")) {
            user_config_error("Python distribution '" + package.requested_name +
                              "' is missing its version");
        }
        const std::string version =
            yaml_scalar(package.user_config["version"], "Python distribution version");
        if (version.empty() || version.find('@') != std::string::npos ||
            version.find('\n') != std::string::npos || version.find('\r') != std::string::npos) {
            user_config_error("Python distribution '" + package.requested_name +
                              "' has an invalid version '" + version + "'");
        }
        return package.database_config->name + "==" + version;
    }

    bool plan_dependency_uses_python(const std::string& dependency,
                                     const UserConfigParserContext& context) {
        if (dependency == "python") {
            return true;
        }
        const auto parsed = context.package_indices.find(dependency);
        return parsed != context.package_indices.end() &&
               context.packages[parsed->second].database_config->toolchain() == Toolchain::Python;
    }

    void load_parser_context(const YAML::Node& user_config,
                             const UserConfigParserSettings& settings,
                             UserConfigParserContext& context) {
        if (!user_config.IsMap() || !yaml_has(user_config, "kez") || !user_config["kez"].IsMap()) {
            user_config_error("root must contain a kez map");
        }
        if (!yaml_has(user_config, "recipe") || !user_config["recipe"].IsMap() ||
            !yaml_has(user_config["recipe"], "dependencies") ||
            !user_config["recipe"]["dependencies"].IsSequence()) {
            user_config_error("recipe.dependencies must be a sequence");
        }

        context.user_config = user_config;
        context.settings    = settings;
        for (const YAML::Node& dependency : user_config["recipe"]["dependencies"]) {
            context.dependencies.insert(yaml_scalar(dependency, "dependency name"));
        }

        if (yaml_has(user_config["recipe"], "abstract_packages")) {
            const YAML::Node abstract_packages = user_config["recipe"]["abstract_packages"];
            if (!abstract_packages.IsMap()) {
                user_config_error("recipe.abstract_packages must be a map");
            }
            for (const auto& selection : abstract_packages) {
                const std::string abstract_name =
                    yaml_scalar(selection.first, "abstract package name");
                const std::string implementation =
                    yaml_scalar(selection.second, "abstract package implementation");
                const PackageConfigPtr config = get_db_config(abstract_name);
                if (config->type != PackageType::Abstract ||
                    std::find(config->implementations.begin(), config->implementations.end(),
                              implementation) == config->implementations.end()) {
                    user_config_error("'" + implementation +
                                      "' does not implement abstract package '" + abstract_name +
                                      "'");
                }
                context.abstract_packages.emplace(abstract_name, implementation);
                for (const std::string& candidate : config->implementations) {
                    ParsedOptionState state;
                    state.enabled = candidate == implementation;
                    context.named_option_values[abstract_name + ".use-" + candidate] = state;
                }
            }
        }

        const YAML::Node kez = user_config["kez"];
        for (const auto& entry : kez) {
            const std::string package_name = yaml_scalar(entry.first, "package name");
            if (context.dependencies.find(package_name) == context.dependencies.end()) {
                user_config_error("package '" + package_name +
                                  "' is absent from recipe.dependencies");
            }
        }

        for (const YAML::Node& dependency_node : user_config["recipe"]["dependencies"]) {
            const std::string dependency = yaml_scalar(dependency_node, "dependency name");
            if (context.package_indices.find(dependency) != context.package_indices.end()) {
                continue;
            }
            if (!yaml_has(kez, dependency)) {
                if (get_db_config(dependency)->type == PackageType::System) {
                    continue;
                }
                user_config_error("non-system dependency '" + dependency +
                                  "' is absent from the kez map");
            }
            const YAML::Node user_package = kez[dependency];
            if (!user_package.IsMap()) {
                user_config_error("package '" + dependency + "' must be a map");
            }
            PackageConfigPtr config = get_db_config(dependency, database_version(user_package));
            std::optional<Build> transformed_build = uconf_generator::transformed_build(
                *config, context.dependencies, context.abstract_packages,
                package_compiler(user_package));
            const std::size_t index = context.packages.size();
            context.package_indices.emplace(dependency, index);
            context.package_aliases.emplace(config->name, dependency);
            ParsedUserPackage package {
                dependency, user_package, std::move(config), std::move(transformed_build), {}, {}};
            index_user_package_configurations(package);
            context.packages.push_back(std::move(package));
        }
    }

    /** @brief Reject stale dependency lists and incompatible versions in edited user configs. */
    void validate_selected_dependencies(UserConfigParserContext& context) {
        for (const auto& package : context.packages) {
            if (package.database_config->type == PackageType::MPI &&
                !parser_is_install_target(package.requested_name, context))
                continue;
            context.current_package = package.requested_name;
            for (const auto& dependency : package.database_config->dependencies) {
                const auto selected    = context.abstract_packages.find(dependency.name);
                const std::string name = selected == context.abstract_packages.end()
                                             ? dependency.name
                                             : selected->second;
                if (!context.dependencies.count(name)) {
                    user_config_error("package '" + package.requested_name +
                                      "' is missing required dependency '" + name + "'");
                }
                if (dependency.constraints.empty()) continue;
                const std::string version =
                    resolve_parser_scalar("${" + name + ".version}", context);
                for (const auto& constraint : dependency.constraints) {
                    if (!version_satisfies_constraint(version, constraint)) {
                        user_config_error("version '" + version + "' of dependency '" + name +
                                          "' does not satisfy " + constraint.op +
                                          constraint.version + " required by '" +
                                          package.requested_name + "'");
                    }
                }
            }
        }
        context.current_package.clear();
    }

    /** @brief Describe build inputs without transient fetch/cache command choices. */
    YAML::Node package_build_inputs(const ParsedUserPackage& package,
                                    UserConfigParserContext& context) {
        context.current_package = package.requested_name;
        YAML::Node inputs;
        inputs["configuration"] = YAML::Clone(package.user_config);
        inputs["recipe"]        = load_yaml_file(package.database_config->recipe_path);
        inputs["architecture"]  = context.settings.architecture;
        if (package.database_config->type != PackageType::Package)
            inputs["target"] = parser_is_install_target(package.requested_name, context);
        inputs["system"]           = context.settings.system_prefix.string();
        inputs["compilers"]        = context.settings.compilers_prefix.string();
        inputs["mpis"]             = context.settings.mpis_prefix.string();
        inputs["vendors"]          = context.settings.vendors_prefix.string();
        inputs["cxx_runtime"]      = parser_cxx_runtime(context).string();
        inputs["finalize_runtime"] = context.settings.finalize_runtime;
        std::vector<std::string> names;
        for (const auto& entry : context.settings.architecture_variants)
            names.push_back(entry.first);
        std::sort(names.begin(), names.end());
        for (const auto& name : names)
            inputs["architecture_variants"][name] = context.settings.architecture_variants.at(name);
        names.clear();
        for (const auto& entry : context.settings.external_packages) names.push_back(entry.first);
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            const auto& external                = context.settings.external_packages.at(name);
            inputs["external"][name]["prefix"]  = external.prefix;
            inputs["external"][name]["version"] = external.version;
        }
        return inputs;
    }

    /** @brief Include dependency identities so changing a library rebuilds its consumers too. */
    void attach_build_provenance(BashCommandPlan& plan, UserConfigParserContext& context) {
        std::unordered_set<std::string> names;
        for (const auto& package : context.packages) names.insert(package.requested_name);
        DependencyGraph graph;
        std::unordered_map<std::string, YAML::Node> inputs;
        for (const auto& package : context.packages) {
            graph[package.requested_name] = generate_package_dependencies(package, context, names);
            inputs.emplace(package.requested_name, package_build_inputs(package, context));
        }
        for (const auto& package : plan) {
            context.current_package              = package.package;
            inputs.at(package.package)["prefix"] = parser_package_prefix(package.package, context);
            const auto& parsed = context.packages.at(context.package_indices.at(package.package));
            std::vector<std::string> source_commands;
            append_source_commands(parsed, context, source_commands);
            const std::unordered_set<std::string> fetch(source_commands.begin(),
                                                        source_commands.end());
            std::vector<std::string> build_commands;
            for (const auto& command : package.commands)
                if (!fetch.count(command)) build_commands.push_back(command);
            inputs.at(package.package)["commands"] = build_commands;
        }
        std::unordered_map<std::string, std::string> identities;
        for (const auto& name : topological_sort(graph)) {
            std::string identity = YAML::Dump(inputs.at(name));
            auto dependencies    = graph.at(name);
            std::sort(dependencies.begin(), dependencies.end());
            for (const auto& dependency : dependencies)
                identity += '\0' + dependency + '\0' + identities.at(dependency);
            identities[name] = content_fingerprint(identity);
        }
        for (auto& package : plan) {
            package.fingerprint  = identities.at(package.package);
            package.build_inputs = inputs.at(package.package);
        }
        context.current_package.clear();
    }

}  // namespace

UserConfigParserSettings load_user_config_parser_settings(
    const std::filesystem::path& install_prefix) {
    const char* home_value = std::getenv("KEZ_HOME");
    const char* work_value = std::getenv("KEZ_WORKDIR");
    const char* arch_value = std::getenv("KEZ_ARCH");
    if (home_value == nullptr || work_value == nullptr || arch_value == nullptr) {
        user_config_error("KEZ_HOME, KEZ_WORKDIR, and KEZ_ARCH must be set");
    }

    UserConfigParserSettings result;
    result.install_prefix = install_prefix;
    result.kez_home       = home_value;
    result.architecture   = arch_value;

    const std::filesystem::path work_directory = work_value;
    const YAML::Node manifest = cached_yaml_load(result.kez_home / "manifest.yaml");
    result.system_prefix      = configured_path(manifest, work_directory, "system");
    result.compilers_prefix   = configured_path(manifest, work_directory, "compilers");
    result.mpis_prefix        = configured_path(manifest, work_directory, "mpis");
    result.vendors_prefix     = configured_path(manifest, work_directory, "vendors");
    result.cache_prefix       = configured_path(manifest, work_directory, "cache");

    const YAML::Node config = cached_yaml_load(work_directory / "config.yaml");
    if (yaml_has(config, "settings")) {
        const YAML::Node settings = config["settings"];
        if (yaml_has(settings, "n_proc_for_build")) {
            const std::string jobs =
                yaml_scalar(settings["n_proc_for_build"], "settings.n_proc_for_build");
            std::size_t parsed        = 0;
            const unsigned long value = std::stoul(jobs, &parsed);
            if (parsed != jobs.size() || value == 0 ||
                value > std::numeric_limits<unsigned int>::max()) {
                user_config_error("settings.n_proc_for_build must be a positive integer");
            }
            result.parallel_jobs = static_cast<unsigned int>(value);
        }
        if (yaml_has(settings, "external")) {
            if (!settings["external"].IsMap()) {
                user_config_error("settings.external must be a map");
            }
            for (const auto& entry : settings["external"]) {
                const std::string name = yaml_scalar(entry.first, "external package name");
                if (!entry.second.IsMap()) {
                    user_config_error("external package setting '" + name + "' must be a map");
                }
                result.external_packages[name] = {optional_scalar(entry.second, "prefix"),
                                                  optional_scalar(entry.second, "version")};
            }
        }
    }

    const std::filesystem::path architecture_path =
        result.kez_home / "heuristics" / "architecture.yaml";
    if (std::filesystem::is_regular_file(architecture_path)) {
        const YAML::Node architecture = cached_yaml_load(architecture_path);
        if (yaml_has(architecture, "architecture")) {
            for (const auto& entry : architecture["architecture"]) {
                const std::string variant = yaml_scalar(entry.first, "architecture variant");
                if (entry.second.IsMap() && yaml_has(entry.second, result.architecture)) {
                    result.architecture_variants[variant] = yaml_scalar(
                        entry.second[result.architecture], "architecture variant value");
                }
            }
        }
    }
    return result;
}

void resolve_generated_patch_defaults(YAML::Node& user_config,
                                      const UserConfigParserSettings& settings) {
    UserConfigParserContext context;
    load_parser_context(user_config, settings, context);
    precompute_parser_values(context);
    for (const ParsedUserPackage& package : context.packages) {
        if (!yaml_has(package.user_config, "patches")) {
            continue;
        }
        context.current_package   = package.requested_name;
        const std::string version = yaml_has(package.user_config, "version")
                                        ? yaml_scalar(package.user_config["version"], "version")
                                        : "";
        const std::vector<PatchRule> rules =
            applicable_patch_rules(*package.database_config, version);
        for (YAML::Node patch : user_config["kez"][package.requested_name]["patches"]) {
            const std::string name = yaml_scalar(patch["name"], "patch name");
            const auto rule        = std::find_if(
                rules.begin(), rules.end(),
                [&name](const PatchRule& candidate) { return candidate.name == name; });
            if (rule == rules.end()) {
                user_config_error("generated patch is missing its rule: " + name);
            }
            patch["enabled"] = apply_parser_conditions(
                rule->enabled, rule->enabled.default_value.value_or(false), context);
        }
    }
}

BashCommandPlan parse_user_config(const YAML::Node& user_config,
                                  const UserConfigParserSettings& settings) {
    UserConfigParserContext context;
    load_parser_context(user_config, settings, context);
    validate_selected_dependencies(context);
    initialize_parser_runtime(context);
    precompute_parser_values(context);

    std::unordered_map<std::string, std::vector<std::string>> commands_by_package;
    for (const ParsedUserPackage& package : context.packages) {
        commands_by_package.emplace(package.requested_name,
                                    generate_package_commands(package, context));
    }
    std::unordered_set<std::string> buildable_packages;
    std::vector<std::filesystem::path> plan_prefixes;
    for (const auto& [package, commands] : commands_by_package) {
        if (commands.empty()) {
            continue;
        }
        buildable_packages.insert(package);
        context.current_package = package;
        plan_prefixes.push_back(parser_package_prefix(package, context));
    }
    warn_missing_toolchains(context, plan_prefixes);

    BashCommandPlan result;
    const YAML::Node dependencies = user_config["recipe"]["dependencies"];
    std::vector<std::string> dependency_names;
    dependency_names.reserve(dependencies.size());
    for (const YAML::Node& dependency : dependencies) {
        dependency_names.push_back(yaml_scalar(dependency, "dependency name"));
    }
    for (auto current = dependency_names.rbegin(); current != dependency_names.rend(); ++current) {
        const std::string& package = *current;
        const auto commands        = commands_by_package.find(package);
        if (commands != commands_by_package.end() && !commands->second.empty()) {
            const auto parsed = context.package_indices.find(package);
            if (parsed == context.package_indices.end()) {
                user_config_error("internal package state is missing for '" + package + "'");
            }
            const ParsedUserPackage& parsed_package = context.packages[parsed->second];
            std::vector<std::string> package_dependencies =
                generate_package_dependencies(parsed_package, context, buildable_packages);
            if (!context.runtime_package.empty() && !context.runtime_build_inputs.count(package) &&
                buildable_packages.count(context.runtime_package) &&
                std::find(package_dependencies.begin(), package_dependencies.end(),
                          context.runtime_package) == package_dependencies.end())
                package_dependencies.push_back(context.runtime_package);
            const bool requires_python_environment =
                package != "python" &&
                (parsed_package.database_config->toolchain() == Toolchain::Python ||
                 std::any_of(package_dependencies.begin(), package_dependencies.end(),
                             [&](const std::string& dependency) {
                                 return plan_dependency_uses_python(dependency, context);
                             }));
            result.push_back({package, commands->second, std::move(package_dependencies),
                              python_distribution_requirement(parsed_package),
                              requires_python_environment});
            if (context.runtime_build_inputs.count(package) &&
                context.runtime_prefix.parent_path() != settings.install_prefix)
                result.back().state_prefix = context.runtime_prefix.parent_path();
        }
    }
    attach_build_provenance(result, context);
    return result;
}

BashCommandPlan parse_user_config(const YAML::Node& user_config,
                                  const std::filesystem::path& install_prefix) {
    return parse_user_config(user_config, load_user_config_parser_settings(install_prefix));
}

BashCommandPlan parse_user_config_file(const std::filesystem::path& path,
                                       const UserConfigParserSettings& settings) {
    if (!std::filesystem::is_regular_file(path)) {
        user_config_error("user configuration file does not exist: " + path.string());
    }
    return parse_user_config(load_yaml_file(path), settings);
}
