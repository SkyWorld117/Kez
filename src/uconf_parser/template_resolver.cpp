/**
 * @file template_resolver.cpp
 * @brief Resolution of package properties, versions, prefixes, and template values.
 */

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdlib>
#include <database/config.hpp>
#include <filesystem>
#include <optional>
#include <runtime/compatibility.hpp>
#include <runtime/compiler_wrapper.hpp>
#include <sstream>
#include <string>
#include <uconf_parser/parser_internal.hpp>
#include <utility>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>
#include <utils/os_release.hpp>
#include <utils/string_utils.hpp>
#include <utils/yaml_utils.hpp>
#include <variant>

/** @brief Prints an invalid-user-configuration error message and terminates the program.
 *  @warning This function does not return; it exits with EXIT_FAILURE. */
[[noreturn]] void user_config_error(const std::string& message) {
    ERROR("Invalid user configuration: " + message);
    exit(EXIT_FAILURE);
}

namespace {

    /**
     * @brief Resolve a package name through the alias map.
     *
     * If @p package_name is registered as an alias in
     * @p context.package_aliases, the canonical (target) name is returned;
     * otherwise @p package_name is returned unchanged.
     *
     * @param context       Parser context holding the alias map
     *                      (@ref UserConfigParserContext::package_aliases).
     * @param package_name  The package name as written by the user (may be an
     *                      alias).
     * @return The canonical package name after alias resolution.
     */
    std::string canonical_package_name(UserConfigParserContext& context,
                                       const std::string& package_name) {
        const auto alias = context.package_aliases.find(package_name);
        return alias == context.package_aliases.end() ? package_name : alias->second;
    }

}  // namespace

/** @brief Retrieve package metadata through parser aliases and caches. */
PackageConfigPtr parser_package_config(UserConfigParserContext& context,
                                       const std::string& package_name) {
    const std::string requested_name = canonical_package_name(context, package_name);
    const auto parsed                = context.package_indices.find(requested_name);
    if (parsed != context.package_indices.end()) {
        return context.packages[parsed->second].database_config;
    }

    const auto cached = context.extra_configs.find(requested_name);
    if (cached != context.extra_configs.end()) {
        return cached->second;
    }
    PackageConfigPtr config = get_db_config(requested_name);
    context.extra_configs.emplace(requested_name, config);
    if (config->name != requested_name) {
        context.package_aliases.emplace(config->name, requested_name);
    }
    return config;
}

namespace {

    /** @brief Retrieves the user's YAML configuration node for a given package name. */
    YAML::Node parser_user_package(UserConfigParserContext& context,
                                   const std::string& package_name) {
        const std::string requested_name = canonical_package_name(context, package_name);
        const auto parsed                = context.package_indices.find(requested_name);
        if (parsed == context.package_indices.end()) {
            return YAML::Node();
        }
        return context.packages[parsed->second].user_config;
    }

    /** @brief Removes the "${" and "}" delimiters from a template string if present. */
    std::string strip_template(const std::string& value) {
        if (value.size() >= 3 && value.rfind("${", 0) == 0 && value.back() == '}') {
            return value.substr(2, value.size() - 3);
        }
        return value;
    }
    /** @brief Resolve host distribution fields and explicitly mapped vendor identifiers. */
    std::string resolve_distribution_template(const std::string& name,
                                              UserConfigParserContext& context) {
        if (!context.os_release.has_value()) {
            context.os_release = read_os_release(context.settings.os_release_root);
        }
        const auto& metadata = *context.os_release;
        const auto field     = [&metadata](const std::string& key) -> std::string {
            const auto value = metadata.find(key);
            if (value == metadata.end() || value->second.empty()) {
                user_config_error("os-release is missing '" + key +
                                  "' required by a distribution template");
            }
            return value->second;
        };
        if (name == "kez.distro" || name == "kez.distro.id") return field("ID");
        const std::string version = field("VERSION_ID");
        if (name == "kez.distro.version") return version;
        const std::string major = version.substr(0, version.find('.'));
        if (name == "kez.distro.version.major") return major;

        const std::string variant = name.substr(std::string("kez.distro.").size());
        const auto path           = context.settings.kez_home / "heuristics/distribution.yaml";
        const YAML::Node mappings = cached_yaml_load(path);
        if (!yaml_has(mappings, "distribution") || !mappings["distribution"].IsMap()) {
            user_config_error("'" + path.string() + "' must define a distribution map");
        }
        const YAML::Node distributions = mappings["distribution"];
        if (!yaml_has(distributions, variant) || !distributions[variant].IsMap()) {
            user_config_error("distribution variant '" + variant + "' is not defined in '" +
                              path.string() + "'");
        }
        const YAML::Node choices             = distributions[variant];
        std::vector<std::string> identifiers = {field("ID")};
        const auto compatible                = metadata.find("ID_LIKE");
        if (compatible != metadata.end()) {
            std::istringstream input(compatible->second);
            std::string identifier;
            while (input >> identifier) append_unique(identifiers, identifier);
        }
        for (const auto& identifier : identifiers) {
            if (!yaml_has(choices, identifier)) continue;
            const YAML::Node versions = choices[identifier];
            if (!versions.IsMap()) {
                user_config_error("distribution mapping '" + variant + "." + identifier +
                                  "' must be a version map");
            }
            for (const auto& candidate : {version, major}) {
                if (yaml_has(versions, candidate)) {
                    const std::string value =
                        yaml_scalar(versions[candidate], "distribution mapping");
                    if (value.empty()) user_config_error("distribution mapping must not be empty");
                    return value;
                }
            }
        }
        user_config_error("no distribution mapping for '" + variant + "' on '" + field("ID") + " " +
                          version + "'; add a verified mapping to '" + path.string() + "'");
    }

    /** @brief Returns the name-version pair of the compiler selected for the current package. */
    std::pair<std::string, std::string> current_compiler(UserConfigParserContext& context) {
        YAML::Node user_package   = parser_user_package(context, context.current_package);
        std::string specification = "system";
        if (yaml_has(user_package, "compiler")) {
            specification = yaml_scalar(user_package["compiler"], "package compiler");
        }
        if (specification == "system") {
            return {"gcc", "system"};
        }
        const std::size_t separator = specification.find('@');
        if (separator == std::string::npos || separator == 0 ||
            separator + 1 == specification.size()) {
            user_config_error("compiler specification '" + specification +
                              "' must be 'system' or '<name>@<version>'");
        }
        return {specification.substr(0, separator), specification.substr(separator + 1)};
    }

    /**
     * @brief Return the selected build-compiler version for a package in its namespace.
     *
     * The selected compiler can have the same name as the package being built
     * (for example, GCC 15 building GCC 16). NVIDIA compiler properties can
     * also refer to their parent package. Both references belong to the build
     * compiler namespace and must not inherit the target package's version.
     */
    std::optional<std::string> selected_compiler_package_version(const std::string& requested_name,
                                                                 UserConfigParserContext& context) {
        const auto [compiler_name, compiler_version] = current_compiler(context);
        if (requested_name == compiler_name) {
            return compiler_version;
        }
        if (compiler_version == "system" || compiler_version == "latest") {
            return std::nullopt;
        }
        const PackageConfigPtr compiler_config = parser_package_config(context, compiler_name);
        const Property* parent_prop            = find_property(*compiler_config, "parent");
        if (parent_prop == nullptr || !std::holds_alternative<std::string>(parent_prop->data)) {
            return std::nullopt;
        }
        return std::get<std::string>(parent_prop->data) == requested_name
                   ? std::optional<std::string>(compiler_version)
                   : std::nullopt;
    }

    /** @brief Checks whether a compiler name corresponds to an NVIDIA compiler (nvhpc, nvc, or nvcc). */
    bool is_nvidia_compiler(const std::string& compiler) {
        return compiler.find("nvhpc") != std::string::npos || compiler == "nvc" ||
               compiler == "nvcc";
    }

    /** @brief Formats a filesystem path as a -I compiler flag. */
    std::string format_include_path(const std::string& path) { return "-I" + path; }

    /** @brief Formats a library path as -L and -Xlinker -rpath flags for NVIDIA compilers. */
    std::string format_nvidia_library_path(const std::string& path) {
        return "-L" + path + " -Xlinker -rpath," + path;
    }

    /** @brief Formats a library path as -L and -rpath flags, using NVIDIA-specific syntax when the active compiler is an NVIDIA compiler. */
    std::string format_library_path(const std::string& path, UserConfigParserContext& context) {
        return is_nvidia_compiler(current_compiler(context).first)
                   ? format_nvidia_library_path(path)
                   : "-L" + path + " -Wl,-rpath," + path;
    }

    /** @brief Applies parser conditions to a ConfigurableValue<std::string>, returning the resulting string. */
    std::string apply_string_value(const ConfigurableValue<std::string>& configurable,
                                   UserConfigParserContext& context) {
        const std::string base = configurable.default_value.value_or("");
        return apply_parser_conditions(configurable, base, context);
    }

    /** @brief Resolve an option or environment value while rejecting reference cycles. */
    std::string resolve_named_value(const std::string& name, const std::string& value,
                                    UserConfigParserContext& context) {
        if (!context.resolving_templates.emplace(name).second) {
            user_config_error("cyclic template reference involving '" + name + "'");
        }
        const std::string result = resolve_parser_scalar(value, context);
        context.resolving_templates.erase(name);
        return result;
    }

    /** @brief Resolves a declared property value from a PackageConfig, applying conditions and recursive template resolution. */
    std::string resolve_declared_property(const std::string& template_name,
                                          const PackageConfig& config,
                                          const std::string& property_name,
                                          UserConfigParserContext& context) {
        const Property* property = find_property(config, property_name);
        if (property == nullptr) {
            user_config_error("property '" + property_name + "' does not exist for package '" +
                              config.name + "'");
        }
        if (!context.resolving_templates.emplace(template_name).second) {
            user_config_error("cyclic template reference involving '" + template_name + "'");
        }

        std::string value;
        if (std::holds_alternative<std::string>(property->data)) {
            value = std::get<std::string>(property->data);
        } else {
            value = apply_string_value(std::get<ConfigurableValue<std::string>>(property->data),
                                       context);
        }
        value = resolve_parser_scalar(value, context);
        context.resolving_templates.erase(template_name);
        return value;
    }

    /** @brief Resolves the version string for a package from user config, database config, or state file. */
    std::string parser_package_version(const std::string& package_name,
                                       UserConfigParserContext& context) {
        const std::string requested_name = canonical_package_name(context, package_name);
        if (context.compiler_template_depth != 0) {
            const std::optional<std::string> compiler_version =
                selected_compiler_package_version(requested_name, context);
            if (compiler_version.has_value()) {
                return *compiler_version;
            }
        }

        YAML::Node user_package = parser_user_package(context, requested_name);
        if (yaml_has(user_package, "version")) {
            std::string version = yaml_scalar(user_package["version"], "package version");
            const std::size_t local_separator = version.find('@');
            if (local_separator != std::string::npos) {
                version = version.substr(0, local_separator);
            }
            return version;
        }

        const PackageConfigPtr config = parser_package_config(context, requested_name);
        if (config->type == PackageType::External) {
            const auto external = context.settings.external_packages.find(requested_name);
            if (external == context.settings.external_packages.end() ||
                external->second.version.empty()) {
                user_config_error("external package '" + requested_name +
                                  "' has no configured version");
            }
            return external->second.version;
        }
        if (config->type == PackageType::System) {
            const std::filesystem::path state_path = context.settings.system_prefix / "state.yaml";
            if (!std::filesystem::is_regular_file(state_path)) {
                user_config_error("system package state file does not exist: " +
                                  state_path.string());
            }
            const YAML::Node state = load_yaml_file(state_path);
            if (yaml_has(state, "state") && yaml_has(state["state"], requested_name)) {
                YAML::Node value = state["state"][requested_name];
                return value.IsMap() && yaml_has(value, "version")
                           ? yaml_scalar(value["version"], "system package version")
                           : yaml_scalar(value, "system package version");
            }
            if (yaml_has(state, "kez") && yaml_has(state["kez"], requested_name) &&
                yaml_has(state["kez"][requested_name], "version")) {
                return yaml_scalar(state["kez"][requested_name]["version"],
                                   "system package version");
            }
            user_config_error("system package '" + requested_name + "' is absent from state.yaml");
        }

        const std::optional<std::string> compiler_version =
            selected_compiler_package_version(requested_name, context);
        if (compiler_version.has_value()) {
            return *compiler_version;
        }
        if (config->source.has_value() && !config->source->releases.empty()) {
            return config->source->releases.front().version;
        }
        user_config_error("package '" + requested_name + "' has no version");
    }

    /** @brief Resolves a template name to its base value without applying overrides. */
    std::string resolve_parser_template_base(const std::string& name,
                                             UserConfigParserContext& context) {
        if (name == "source") {
            return (context.settings.install_prefix / ".tmp" / context.current_package / "source")
                .string();
        }
        if (name == "kez.prefix") {
            return context.settings.install_prefix.string();
        }
        if (name == "kez.distro" || name.rfind("kez.distro.", 0) == 0) {
            return resolve_distribution_template(name, context);
        }
        if (name == "kez.arch") {
            const auto selected = context.settings.architecture_variants.find("default");
            return selected == context.settings.architecture_variants.end()
                       ? context.settings.architecture
                       : selected->second;
        }
        if (name.rfind("kez.arch.", 0) == 0) {
            const std::string variant = name.substr(9);
            const auto selected       = context.settings.architecture_variants.find(variant);
            return selected == context.settings.architecture_variants.end()
                       ? context.settings.architecture
                       : selected->second;
        }
        if (name.find('.') == std::string::npos) {
            return "${" + name + "}";
        }

        const std::size_t separator             = name.find('.');
        std::string package_name                = name.substr(0, separator);
        const std::string template_package_name = package_name;
        const std::string property_name         = name.substr(separator + 1);

        if (package_name == "compiler") {
            const auto [compiler_name, compiler_version] = current_compiler(context);
            if (property_name == "name") return compiler_name;
            ++context.compiler_template_depth;
            if (property_name == "bindir") {
                const auto directory =
                    std::filesystem::path(parser_package_prefix(compiler_name, context)) / "bin";
                --context.compiler_template_depth;
                return directory.string();
            }
            if (property_name == "prefix") {
                const std::string value = parser_package_prefix(compiler_name, context);
                --context.compiler_template_depth;
                return value;
            }
            PackageConfigPtr compiler = get_db_config(
                compiler_name, compiler_version == "system" ? "latest" : compiler_version);
            if (find_property(*compiler, property_name) == nullptr) {
                if (property_name == "incflags" && find_property(*compiler, "include") != nullptr) {
                    const std::string value =
                        format_include_path(resolve_parser_scalar("${compiler.include}", context));
                    --context.compiler_template_depth;
                    return value;
                }
                if (property_name == "ldflags" && find_property(*compiler, "lib") != nullptr) {
                    const std::string path  = resolve_parser_scalar("${compiler.lib}", context);
                    const std::string value = format_library_path(path, context);
                    --context.compiler_template_depth;
                    return value;
                }
            }
            const std::string value =
                resolve_declared_property(name, *compiler, property_name, context);
            --context.compiler_template_depth;
            return value;
        }

        const auto abstract = context.abstract_packages.find(package_name);
        if (abstract != context.abstract_packages.end()) {
            if (property_name.rfind("use-", 0) == 0) {
                return property_name.substr(4) == abstract->second ? "true" : "false";
            }
            package_name = abstract->second;
        }

        if (property_name.rfind("config.", 0) == 0) {
            const PackageConfigPtr config = parser_package_config(context, package_name);
            const std::string key         = config->name + ".config." + property_name.substr(7);
            const auto state              = context.named_option_values.find(key);
            if (state == context.named_option_values.end()) {
                user_config_error("template references unresolved option '" + key + "'");
            }
            if (get_selected_option_value(state->second).empty()) {
                user_config_error("template option '" + key + "' has no value");
            }
            return resolve_named_value(key, get_selected_option_value(state->second), context);
        }
        if (property_name.rfind("env.", 0) == 0) {
            const PackageConfigPtr config = parser_package_config(context, package_name);
            const std::string key         = config->name + ".env." + property_name.substr(4);
            const auto value              = context.named_environment_values.find(key);
            if (value == context.named_environment_values.end()) {
                user_config_error("template references unresolved environment variable '" + key +
                                  "'");
            }
            return resolve_named_value(key, value->second, context);
        }
        if (property_name == "prefix") {
            return parser_package_prefix(package_name, context);
        }
        if (property_name.rfind("version", 0) == 0) {
            std::string version = parser_package_version(package_name, context);
            if (property_name == "version") {
                return version;
            }
            if (property_name == "version.major") {
                const std::size_t dot = version.find('.');
                return dot == std::string::npos ? version : version.substr(0, dot);
            }
            if (property_name == "version.minor") {
                const auto first = version.find('.');
                if (first == std::string::npos || first + 1 == version.size()) {
                    user_config_error("package '" + package_name +
                                      "' has no minor version component: " + version);
                }
                const auto next = version.find('.', first + 1);
                return version.substr(
                    first + 1, next == std::string::npos ? std::string::npos : next - first - 1);
            }
            user_config_error("unknown version sub-property '" + property_name + "' for package '" +
                              package_name + "'");
        }

        const PackageConfigPtr config = parser_package_config(context, package_name);
        if (config->name == "python") {
            const std::filesystem::path virtual_environment =
                context.settings.install_prefix / ".venv";
            if (property_name == "venv") {
                return virtual_environment.string();
            }
            if (property_name == "executable") {
                return (virtual_environment / "bin" / "python").string();
            }
        }
        if (property_name == "incflags" && find_property(*config, property_name) == nullptr) {
            return format_include_path(
                resolve_parser_scalar("${" + template_package_name + ".include}", context));
        }
        if (property_name == "ldflags" && find_property(*config, property_name) == nullptr) {
            const std::string path =
                resolve_parser_scalar("${" + template_package_name + ".lib}", context);
            return format_library_path(path, context);
        }

        return resolve_declared_property(name, *config, property_name, context);
    }

    /** @brief Applies package-level overrides that target the given template name. */
    std::string apply_overrides(const std::string& template_name, std::string value,
                                UserConfigParserContext& context) {
        for (const ParsedUserPackage& package : context.packages) {
            for (const Override& override_value : package.database_config->overrides) {
                if (strip_template(override_value.target) != template_name) {
                    continue;
                }
                if (override_value.condition.has_value() &&
                    !evaluate_parser_condition(*override_value.condition, context)) {
                    continue;
                }
                if (override_value.action == ValueAction::Set) {
                    value = override_value.value;
                } else if (override_value.action == ValueAction::Append) {
                    value += (value.empty() ? "" : " ") + override_value.value;
                } else {
                    value = override_value.value + (value.empty() ? "" : " " + value);
                }
            }
        }
        return value;
    }

    /** @brief Resolves a template name to its final value by calling resolve_parser_template_base and applying overrides. */
    std::string resolve_parser_template(const std::string& name, UserConfigParserContext& context) {
        std::string value = resolve_parser_template_base(name, context);
        if (value == "${" + name + "}") {
            return value;
        }
        return apply_overrides(name, std::move(value), context);
    }
}  // namespace

bool parser_is_install_target(const std::string& requested_name, UserConfigParserContext& context) {
    const YAML::Node recipe = context.user_config["recipe"];
    if (!yaml_has(recipe, "targets") || !recipe["targets"].IsSequence()) {
        return false;
    }
    for (const YAML::Node& target_node : recipe["targets"]) {
        std::string target  = yaml_scalar(target_node, "target package");
        const auto abstract = context.abstract_packages.find(target);
        if (abstract != context.abstract_packages.end()) {
            target = abstract->second;
        }
        if (canonical_package_name(context, target) == requested_name) {
            return true;
        }
    }
    return false;
}

/** @brief Recursively resolves all ${...} template references within a string value. */
std::string parser_compiler_kind(UserConfigParserContext& context) {
    const auto [name, version] = current_compiler(context);
    const auto compiler        = get_db_config(name, version == "system" ? "latest" : version);
    const auto property        = find_property(*compiler, "runtime_kind");
    if (!property) return {};
    const auto value = std::get_if<std::string>(&property->data);
    if (!value || (*value != "gnu" && *value != "nvhpc" && *value != "intel" && *value != "clang"))
        user_config_error("compiler runtime_kind must be gnu, nvhpc, intel or clang");
    return *value;
}

namespace {
    bool gnu_compiler(const PackageConfig& package) {
        const auto property = find_property(package, "runtime_kind");
        const auto value    = property ? std::get_if<std::string>(&property->data) : nullptr;
        return package.type == PackageType::Compiler && value && *value == "gnu";
    }

    /** @brief Collect every GNU requirement in a reused compiler's dependency graph. */
    void collect_compiler_runtime_requirements(const PackageConfig& config,
                                               const std::string& version,
                                               std::unordered_set<std::string>& visited,
                                               std::string& name,
                                               std::vector<DependencyConstraint>& constraints) {
        if (!visited.insert(config.name + "@" + version).second) return;
        const auto parent      = find_property(config, "parent");
        const auto parent_name = parent ? std::get_if<std::string>(&parent->data) : nullptr;
        for (const auto& dependency : config.dependencies) {
            const auto child_version =
                parent_name && *parent_name == dependency.name
                    ? version
                    : resolve_dependency_version(dependency.name, dependency.constraints);
            const auto child = get_db_config(dependency.name, child_version);
            if (gnu_compiler(*child)) {
                if (!name.empty() && name != child->name)
                    user_config_error("Multiple GNU compiler dependencies");
                name = child->name;
                constraints.insert(constraints.end(), dependency.constraints.begin(),
                                   dependency.constraints.end());
            } else {
                collect_compiler_runtime_requirements(*child, child_version, visited, name,
                                                      constraints);
            }
        }
    }

    /** @brief Find one installed GNU compiler satisfying the complete runtime requirement. */
    std::pair<std::filesystem::path, std::string> compiler_runtime_dependency(
        const PackageConfig& config, const std::string& version,
        const UserConfigParserSettings& settings) {
        std::unordered_set<std::string> visited;
        std::string name;
        std::vector<DependencyConstraint> constraints;
        collect_compiler_runtime_requirements(config, version, visited, name, constraints);
        if (name.empty()) return {};
        std::pair<std::filesystem::path, std::string> selected;
        std::error_code error;
        const auto& root = settings.compilers_prefix;
        if (std::filesystem::is_directory(root, error)) {
            std::filesystem::directory_iterator it(root, error), end;
            if (error) user_config_error("Cannot inspect compiler runtime dependencies");
            const auto prefix = name + "-";
            for (; it != end; it.increment(error)) {
                if (error) user_config_error("Cannot inspect compiler runtime dependencies");
                const auto directory = it->path().filename().string();
                if (directory.rfind(prefix, 0) != 0) continue;
                const auto candidate = directory.substr(prefix.size());
                if (!std::all_of(constraints.begin(), constraints.end(),
                                 [&](const auto& constraint) {
                                     return version_satisfies_constraint(candidate, constraint);
                                 }))
                    continue;
                const auto installed = it->path() / name;
                if (!parser_gnu_compiler_installed(installed)) continue;
                if (selected.second.empty() || compare_versions(candidate, selected.second) > 0)
                    selected = {installed, candidate};
            }
            if (error) user_config_error("Cannot inspect compiler runtime dependencies");
        }
        if (selected.first.empty())
            user_config_error("Required GNU runtime for compiler is missing; reinstall " +
                              config.name);
        return selected;
    }

}  // namespace

std::filesystem::path installed_compiler_runtime(const std::string& package,
                                                 const std::string& version,
                                                 const UserConfigParserSettings& settings) {
    return compiler_runtime_dependency(*get_db_config(package, version), version, settings).first;
}

bool parser_gnu_compiler_installed(const std::filesystem::path& prefix) {
    std::error_code error;
    for (const char* file : {"bin/gcc", "lib64/libstdc++.so.6", "lib64/libgcc_s.so.1"})
        if (!std::filesystem::is_regular_file(prefix / file, error)) return false;
    const auto path = prefix.parent_path() / "state.yaml";
    if (!std::filesystem::is_regular_file(path, error)) return false;
    const auto state = cached_yaml_load(path)["state"];
    if (!state.IsSequence()) return false;
    return std::any_of(state.begin(), state.end(), [&](const auto& entry) {
        return entry.IsScalar() && entry.Scalar() == prefix.filename().string();
    });
}

void initialize_parser_runtime(UserConfigParserContext& context) {
    const auto previous = context.current_package;
    std::string selected_version;
    for (const auto& package : context.packages) {
        if (!gnu_compiler(*package.database_config)) continue;
        if (!context.runtime_package.empty())
            user_config_error("Multiple GNU compiler dependencies");
        context.current_package = package.requested_name;
        context.runtime_package = package.requested_name;
        context.runtime_prefix  = parser_package_prefix(package.requested_name, context);
        context.cxx_runtime     = context.runtime_prefix;
        selected_version =
            resolve_parser_scalar("${" + package.requested_name + ".version}", context);
    }
    if (!context.runtime_package.empty()) {
        std::unordered_set<std::string> all;
        for (const auto& package : context.packages) all.insert(package.requested_name);
        std::vector<std::string> pending {context.runtime_package};
        while (!pending.empty()) {
            const auto name = pending.back();
            pending.pop_back();
            if (!context.runtime_build_inputs.insert(name).second) continue;
            const auto found = context.package_indices.find(name);
            if (found == context.package_indices.end()) continue;
            const auto dependencies =
                generate_package_dependencies(context.packages[found->second], context, all);
            pending.insert(pending.end(), dependencies.begin(), dependencies.end());
        }
    }
    if (!context.settings.finalize_runtime) {
        context.current_package = previous;
        return;
    }
    // A newer GNU build compiler may require symbols beyond a dependency's minimum.
    std::unordered_set<std::string> checked_compilers;
    for (const auto& package : context.packages) {
        context.current_package    = package.requested_name;
        const auto [name, version] = current_compiler(context);
        if (version == "system" || !checked_compilers.insert(name + "@" + version).second) continue;
        if (parser_compiler_kind(context) != "gnu") {
            if (context.runtime_package.empty()) {
                const auto requirement = compiler_runtime_dependency(*get_db_config(name, version),
                                                                     version, context.settings);
                if (!requirement.first.empty() &&
                    (selected_version.empty() ||
                     compare_versions(requirement.second, selected_version) >= 0)) {
                    context.cxx_runtime = requirement.first;
                    selected_version    = requirement.second;
                }
            }
            continue;
        }
        if (selected_version.empty() || compare_versions(version, selected_version) > 0) {
            selected_version    = version;
            context.cxx_runtime = resolve_parser_scalar("${compiler.prefix}", context);
        }
    }
    if (context.cxx_runtime.empty())
        context.cxx_runtime = recorded_cxx_runtime(context.settings.install_prefix);
    if (context.cxx_runtime.empty()) {
        for (const auto& package : context.packages) {
            if (package.database_config->type != PackageType::MPI) continue;
            context.current_package = package.requested_name;
            const auto root =
                std::filesystem::path(parser_package_prefix(package.requested_name, context))
                    .parent_path();
            const auto runtime = recorded_cxx_runtime(root);
            if (!runtime.empty()) {
                context.cxx_runtime = runtime;
                break;
            }
        }
    }
    // A process must have one compatible GNU provider across its linked closure.
    // The choice is a build setting and never changes the compiler installation.
    std::filesystem::path explicit_runtime;
    for (const auto& package : context.packages) {
        if (!yaml_has(package.user_config, "gcc_runtime")) continue;
        context.current_package = package.requested_name;
        const auto selected     = resolve_parser_scalar(
            yaml_scalar(package.user_config["gcc_runtime"], "gcc_runtime"), context);
        if (selected.empty() || selected == "auto") continue;
        const auto runtime = gcc_runtime_prefix(selected, context.settings.system_prefix,
                                                context.settings.compilers_prefix);
        if (!explicit_runtime.empty() && explicit_runtime != runtime)
            user_config_error("Conflicting gcc_runtime choices in one environment");
        explicit_runtime = runtime;
    }
    if (!explicit_runtime.empty()) context.cxx_runtime = explicit_runtime;
    context.current_package = previous;
}

bool parser_runtime_build_input(const UserConfigParserContext& context) {
    return context.runtime_build_inputs.count(context.current_package) != 0;
}

std::filesystem::path parser_cxx_runtime(UserConfigParserContext& context) {
    if (!parser_runtime_build_input(context) && !context.cxx_runtime.empty())
        return context.cxx_runtime;
    const auto [name, version] = current_compiler(context);
    if (version != "system" && parser_compiler_kind(context) == "gnu")
        return resolve_parser_scalar("${compiler.prefix}", context);
    return context.settings.system_prefix;
}

std::string resolve_parser_scalar(const std::string& value, UserConfigParserContext& context) {
    std::string result   = value;
    std::size_t position = 0;
    while ((position = result.find("${", position)) != std::string::npos) {
        const std::size_t closing = result.find('}', position + 2);
        if (closing == std::string::npos) {
            user_config_error("unclosed template in value '" + result + "'");
        }
        const std::string name        = result.substr(position + 2, closing - position - 2);
        const std::string replacement = resolve_parser_template(name, context);
        if (replacement == "${" + name + "}") {
            position = closing + 1;
            continue;
        }
        result.replace(position, closing - position + 1, replacement);
        position += replacement.size();
    }
    return result;
}

/** @brief Resolves the installation prefix for a package based on its type and configuration. */
std::string parser_package_prefix(const std::string& package_name,
                                  UserConfigParserContext& context) {
    const auto abstract = context.abstract_packages.find(package_name);
    if (abstract != context.abstract_packages.end()) {
        return parser_package_prefix(abstract->second, context);
    }

    const std::string requested_name = canonical_package_name(context, package_name);
    const PackageConfigPtr config    = parser_package_config(context, requested_name);
    if (config->type == PackageType::System) {
        return context.settings.system_prefix.string();
    }
    if (config->type == PackageType::External) {
        const auto external = context.settings.external_packages.find(requested_name);
        if (external == context.settings.external_packages.end() ||
            external->second.prefix.empty()) {
            user_config_error("external package '" + requested_name + "' has no configured prefix");
        }
        return external->second.prefix;
    }
    if (config->type == PackageType::Vendor) {
        if (context.settings.use_install_prefix_for_managed_target &&
            parser_is_install_target(requested_name, context)) {
            return context.settings.install_prefix.string();
        }
        const Property* prefix = find_property(*config, "prefix");
        if (prefix != nullptr) {
            return resolve_declared_property(config->name + ".prefix", *config, "prefix", context);
        }
        return (context.settings.vendors_prefix /
                (requested_name + "-" + parser_package_version(requested_name, context)))
            .string();
    }
    if (config->type == PackageType::Compiler) {
        if (context.settings.use_install_prefix_for_managed_target &&
            parser_is_install_target(requested_name, context)) {
            return (context.settings.install_prefix / requested_name).string();
        }
        const std::string version = parser_package_version(requested_name, context);
        return version == "system" ? context.settings.system_prefix.string()
                                   : (context.settings.compilers_prefix /
                                      (requested_name + "-" + version) / requested_name)
                                         .string();
    }
    if (config->type == PackageType::MPI) {
        if (context.settings.use_install_prefix_for_managed_target &&
            parser_is_install_target(requested_name, context)) {
            return (context.settings.install_prefix / requested_name).string();
        }
        const std::string version = parser_package_version(requested_name, context);
        if (version == "system") {
            return context.settings.system_prefix.string();
        }
        YAML::Node user_package = parser_user_package(context, requested_name);
        std::string compiler    = "system";
        if (yaml_has(user_package, "compiler")) {
            compiler = yaml_scalar(user_package["compiler"], "MPI compiler");
            std::replace(compiler.begin(), compiler.end(), '@', '-');
        }
        return (context.settings.mpis_prefix / (requested_name + "-" + version + "-" + compiler) /
                requested_name)
            .string();
    }
    if (context.runtime_build_inputs.count(requested_name) && !context.runtime_prefix.empty())
        return (context.runtime_prefix.parent_path() / requested_name).string();
    return (context.settings.install_prefix / requested_name).string();
}

namespace {
    /** @brief Return whether @p name is a single, safe path component. */
    bool is_package_component(const std::string& name) {
        const std::filesystem::path path(name);
        return !name.empty() && name != "." && name != ".." && !path.has_parent_path() &&
               path.filename().string() == name;
    }

    /**
     * @brief Resolve the version a user configuration pins for a package.
     *
     * Mirrors the sources @ref parser_package_version consults for a regular
     * package: the user configuration's @c version field (with any local-source
     * suffix removed) and, failing that, the first source release in the
     * recipe.  Returns @c std::nullopt when neither is available, so that the
     * caller can leave the diagnosis to the parser proper instead of failing a
     * warning-only check.
     */
    std::optional<std::string> configured_package_version(const ParsedUserPackage& package) {
        if (yaml_has(package.user_config, "version")) {
            std::string version = yaml_scalar(package.user_config["version"], "package version");
            const std::size_t local_source = version.find('@');
            if (local_source != std::string::npos) {
                version.erase(local_source);
            }
            return version;
        }
        if (package.database_config->source.has_value() &&
            !package.database_config->source->releases.empty()) {
            return package.database_config->source->releases.front().version;
        }
        return std::nullopt;
    }

    /**
     * @brief Return a package's recipe when the database knows it, else @c nullptr.
     *
     * Unlike @ref parser_package_config this does not fail on an unknown or
     * malformed package *name*: such a specification is left for the parser
     * proper to reject, so that a missing *installation* can be reported as a
     * warning without turning an unknown *recipe* into a fatal error here.  A
     * malformed database is still fatal, exactly as it is for every other
     * @ref get_db_config caller.
     */
    PackageConfigPtr known_package_config(UserConfigParserContext& context, const std::string& name,
                                          const std::string& version) {
        if (!is_package_component(name)) {
            return nullptr;
        }
        const auto parsed = context.package_indices.find(canonical_package_name(context, name));
        if (parsed != context.package_indices.end()) {
            return context.packages[parsed->second].database_config;
        }
        const std::string database = get_env_var_noerr("KEZ_DB");
        if (database.empty() ||
            !std::filesystem::is_directory(std::filesystem::path(database) / name)) {
            return nullptr;
        }
        return get_db_config(name, version);
    }

    /**
     * @brief Return whether @p prefix is @p root or lies inside it.
     *
     * Used to recognise a toolchain installation the plan itself produces: the
     * toolchain prefix is nested under the install prefix of a package that
     * emits build commands (a managed target, or a parent vendor such as
     * @c nvhpc whose tree contains the @c nvhpc-compilers prefix).
     */
    bool prefix_within(const std::string& prefix, const std::filesystem::path& root) {
        const std::filesystem::path relative =
            std::filesystem::path(prefix).lexically_relative(root);
        if (relative.empty()) {
            return false;
        }
        const std::string text = relative.generic_string();
        return text == "." || text.rfind("..", 0) != 0;
    }

    /** @brief Return whether the assembled plan installs the toolchain at @p prefix. */
    bool plan_installs(const std::string& prefix,
                       const std::vector<std::filesystem::path>& plan_prefixes) {
        return std::any_of(
            plan_prefixes.begin(), plan_prefixes.end(),
            [&prefix](const std::filesystem::path& root) { return prefix_within(prefix, root); });
    }

    /**
     * @brief Warn when the build compiler named by a specification is not installed.
     *
     * @ref resolve_parser_scalar is used to expand @c ${compiler.prefix} so that
     * the reported path is exactly the one the generated commands will use,
     * including vendor compilers whose prefix lives outside @c compilers_prefix.
     * The caller must set @ref UserConfigParserContext::current_package to the
     * package being built, because @c ${compiler} resolves per package.
     *
     * @param specification    The @c compiler field of the current package, in
     *                         @c &lt;name&gt;@&lt;version&gt; form.
     * @param context          Parser context positioned on the package to check.
     * @param plan_prefixes    Prefixes the assembled plan installs.
     */
    void warn_missing_compiler(const std::string& specification, UserConfigParserContext& context,
                               const std::vector<std::filesystem::path>& plan_prefixes) {
        const std::size_t separator = specification.find('@');
        if (separator == std::string::npos || separator == 0 ||
            separator + 1 == specification.size()) {
            return;  // Malformed specifications are reported by the parser proper.
        }
        const std::string name        = specification.substr(0, separator);
        const std::string version     = specification.substr(separator + 1);
        const PackageConfigPtr config = known_package_config(context, name, version);
        if (config == nullptr ||
            (config->type != PackageType::Compiler && config->type != PackageType::Vendor)) {
            return;
        }
        const std::string prefix = resolve_parser_scalar("${compiler.prefix}", context);
        if (plan_installs(prefix, plan_prefixes) || std::filesystem::is_directory(prefix)) {
            return;  // The plan produces it, or it is already on disk.
        }
        WARNING("compiler '" + specification + "' is not installed at '" + prefix +
                "'; install it before building packages that use it");
    }

    /**
     * @brief Warn when an MPI implementation selected by the user config is not installed.
     *
     * Only packages of type @ref PackageType::MPI are considered; the prefix is
     * derived by @ref parser_package_prefix so the check honours the MPI
     * directory's @c name-version-compiler layout.
     *
     * @param package        The MPI-typed entry to check.
     * @param context        Parser context positioned on @p package.
     * @param plan_prefixes  Prefixes the assembled plan installs.
     */
    void warn_missing_mpi(const ParsedUserPackage& package, UserConfigParserContext& context,
                          const std::vector<std::filesystem::path>& plan_prefixes) {
        const std::optional<std::string> version = configured_package_version(package);
        if (!version.has_value() || *version == "system") {
            return;  // No pinned version: leave it to the parser proper; system needs no install.
        }
        const std::string prefix = parser_package_prefix(package.requested_name, context);
        if (plan_installs(prefix, plan_prefixes) || std::filesystem::is_directory(prefix)) {
            return;  // The plan produces it, or it is already on disk.
        }
        WARNING("MPI '" + package.requested_name + "@" + *version + "' is not installed at '" +
                prefix + "'; install it before building packages that depend on it");
    }
}  // namespace

void warn_missing_toolchains(UserConfigParserContext& context,
                             const std::vector<std::filesystem::path>& plan_prefixes) {
    const std::string previous_package = context.current_package;
    std::unordered_set<std::string> reported;

    for (const ParsedUserPackage& package : context.packages) {
        context.current_package = package.requested_name;

        std::string specification = "system";
        if (yaml_has(package.user_config, "compiler")) {
            specification = yaml_scalar(package.user_config["compiler"], "package compiler");
        }
        if (specification != "system" && reported.insert("compiler:" + specification).second) {
            warn_missing_compiler(specification, context, plan_prefixes);
        }

        if (package.database_config->type == PackageType::MPI &&
            reported.insert("mpi:" + package.requested_name).second) {
            warn_missing_mpi(package, context, plan_prefixes);
        }
    }
    context.current_package = previous_package;
}
