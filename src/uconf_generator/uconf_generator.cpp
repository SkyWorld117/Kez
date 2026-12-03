#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cli/cli_utils.hpp>
#include <cstdlib>
#include <database/config.hpp>
#include <database/database.hpp>
#include <database/patch_rules.hpp>
#include <dependency_resolver/resolve_dependencies.hpp>
#include <filesystem>
#include <optional>
#include <string>
#include <uconf_generator/config_transformer.hpp>
#include <uconf_generator/configurations_filter.hpp>
#include <uconf_generator/stages_filter.hpp>
#include <uconf_generator/uconf_generator.hpp>
#include <uconf_parser/user_config_parser.hpp>
#include <unordered_set>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>
#include <utils/string_utils.hpp>
#include <utils/yaml_utils.hpp>
#include <vector>

namespace {

    /**
     * @brief Determine the default compiler family from the environment
     *        configuration.
     *
     * Reads the `KEZ_WORKDIR` environment variable and looks for a
     * `config.yaml` file inside that directory.
     *
     * @return The configured default compiler family as a string, or
     *         "system" if none is configured.
     */
    std::string configured_default_compiler() {
        const std::string work_directory = get_env_var_noerr("KEZ_WORKDIR");
        const std::filesystem::path path = std::filesystem::path(work_directory) / "config.yaml";
        const YAML::Node document        = cached_yaml_load(path);
        return yaml_scalar(document["settings"]["default_compiler"], "settings.default_compiler");
    }

    std::unordered_set<std::string> resolved_targets(
        const std::vector<std::string>& target_packages,
        const AbstractPackageSelections& abstract_packages) {
        std::unordered_set<std::string> result;
        result.reserve(target_packages.size());
        for (const std::string& target : target_packages) {
            const auto selected = abstract_packages.find(target);
            result.insert(selected == abstract_packages.end() ? target : selected->second);
        }
        return result;
    }

    std::string get_latest_existing_version(const std::string& package_name,
                                            const std::string& path_name, PackageType type) {
        const std::filesystem::path root = configured_work_path(path_name);
        if (!std::filesystem::is_directory(root)) {
            return {};
        }

        std::string latest_version;
        const std::string prefix = package_name + "-";

        for (auto it : std::filesystem::directory_iterator(root)) {
            if (!it.is_directory()) continue;
            std::string dirname = it.path().filename().string();
            if (dirname.rfind(prefix, 0) != 0) continue;
            std::string version = dirname.substr(prefix.size());
            if (type == PackageType::MPI) {
                // Directory format: <name>-<version>-<compiler> where <compiler>
                // is either "system" or a "<compiler_name>-<compiler_version>"
                // pair.  MPI versions are semver-like (dots only, never dashes),
                // so the first dash always separates version from compiler.
                std::size_t first_dash = version.find('-');
                if (first_dash != std::string::npos) {
                    version = version.substr(0, first_dash);
                }
            }

            if (!version.empty()) {
                if (latest_version.empty() || compare_versions(version, latest_version) > 0) {
                    latest_version = version;
                }
            }
        }
        return latest_version;
    }

    /** @brief Select one release consistently for a package and its required build compiler. */
    std::string selected_release(const PackageConfig& package, const std::string& resolved,
                                 bool explicit_version) {
        if (!package.source || package.source->releases.empty()) return {};
        std::string version = resolved.empty() || resolved == "latest"
                                  ? package.source->releases.front().version
                                  : resolved;
        if (!explicit_version &&
            (package.type == PackageType::MPI || package.type == PackageType::Vendor)) {
            const auto existing = get_latest_existing_version(
                package.name, package.type == PackageType::MPI ? "mpis" : "vendors", package.type);
            if (!existing.empty()) version = existing;
        }
        return version;
    }

    /** @brief Resolve a recipe's required compiler through its declared dependency. */
    std::string required_build_compiler(
        const PackageConfig& package, const std::string& fallback,
        const std::unordered_map<std::string, std::string>& versions) {
        const auto property = find_property(package, "build_compiler");
        if (!property) return fallback;
        const auto name = std::get_if<std::string>(&property->data);
        if (!name || name->empty() ||
            std::none_of(package.dependencies.begin(), package.dependencies.end(),
                         [&](const auto& dependency) { return dependency.name == *name; })) {
            ERROR("build_compiler must name a declared compiler dependency of '" + package.name +
                  "'");
            exit(EXIT_FAILURE);
        }
        auto compiler = get_db_config(*name);
        if (const auto parent = find_property(*compiler, "parent")) {
            const auto value = std::get_if<std::string>(&parent->data);
            if (!value) {
                ERROR("Compiler parent must be a package name");
                exit(EXIT_FAILURE);
            }
            compiler = get_db_config(*value);
        }
        const auto version = versions.find(compiler->name);
        const auto selected =
            selected_release(*compiler, version == versions.end() ? "latest" : version->second,
                             version != versions.end());
        if (selected.empty()) {
            ERROR("build_compiler has no release: " + *name);
            exit(EXIT_FAILURE);
        }
        return *name + "@" + selected;
    }

    void apply_option_list_selections(YAML::Node options,
                                      const std::unordered_map<std::string, bool>& selections) {
        if (!options || !options.IsSequence()) {
            return;
        }
        for (YAML::Node option : options) {
            if (!option["name"] || !option["name"].IsScalar()) {
                continue;
            }
            const auto selected = selections.find(option["name"].as<std::string>());
            if (selected != selections.end()) {
                option["enabled"] = selected->second;
            }
        }
    }

    /** @brief Apply interactive enabled states to top-level and stage options. */
    void apply_option_selections(YAML::Node package_output,
                                 const std::unordered_map<std::string, bool>& selections) {
        const YAML::Node build = package_output["build"];
        if (!build || !build.IsMap()) {
            return;
        }
        const YAML::Node configurations = build["configurations"];
        if (configurations && configurations.IsMap()) {
            apply_option_list_selections(configurations["options"], selections);
        }
        const YAML::Node stages = build["stages"];
        if (!stages || !stages.IsSequence()) {
            return;
        }
        for (YAML::Node stage : stages) {
            const YAML::Node stage_configurations = stage["configurations"];
            if (stage_configurations && stage_configurations.IsMap()) {
                apply_option_list_selections(stage_configurations["options"], selections);
            }
        }
    }

    bool append_package_config(YAML::Node& output, const PackageConfig& package,
                               const std::vector<std::string>& all_dependencies,
                               const std::unordered_set<std::string>& all_dependency_set,
                               const std::unordered_set<std::string>& target_packages,
                               const AbstractPackageSelections& abstract_packages,
                               const InteractiveOptionSelections& option_selections,
                               const std::string& default_compiler,
                               const std::string& resolved_version = "",
                               bool explicit_version               = false) {
        YAML::Node package_output(YAML::NodeType::Map);
        std::string selected_version;
        if (package.description.has_value()) {
            package_output["description"] = *package.description;
        }
        if (package.source.has_value() && !package.source->releases.empty()) {
            // Use the dependency-resolved version when a specific version
            // was constrained; otherwise fall back to the first release.
            selected_version = selected_release(package, resolved_version, explicit_version);
            package_output["version"] = selected_version;
        }
        if (package.type != PackageType::Vendor && package.type != PackageType::External &&
            package.toolchain() != Toolchain::Python) {
            // A compiler required by another package must bootstrap independently
            // of that consumer (which may itself be a vendor compiler).
            package_output["compiler"] =
                package.type == PackageType::Compiler && !target_packages.count(package.name)
                    ? "system"
                    : default_compiler;
            package_output["gcc_runtime"] = "auto";
        }

        const std::vector<PatchRule> patches = applicable_patch_rules(package, selected_version);
        bool conditional_patches             = false;
        if (!patches.empty()) {
            YAML::Node patch_output(YAML::NodeType::Sequence);
            for (const PatchRule& patch : patches) {
                YAML::Node item(YAML::NodeType::Map);
                item["name"]        = patch.name;
                item["enabled"]     = patch.enabled.default_value.value_or(false);
                conditional_patches = conditional_patches || !patch.enabled.conditions.empty();
                patch_output.push_back(item);
            }
            package_output["patches"] = patch_output;
        }

        const bool include_build = package.type != PackageType::MPI ||
                                   target_packages.find(package.name) != target_packages.end();
        if (include_build && package.build.has_value()) {
            const std::optional<Build> build = uconf_generator::transformed_build(
                package, all_dependency_set, abstract_packages,
                package_output["compiler"] ? package_output["compiler"].as<std::string>()
                                           : default_compiler);
            YAML::Node build_output(YAML::NodeType::Map);
            if (build->configurations.has_value()) {
                YAML::Node configurations = filtered_configurations(
                    *build->configurations, all_dependencies, abstract_packages);
                if (configurations.size() != 0) {
                    build_output["configurations"] = configurations;
                }
            }

            YAML::Node stages = filtered_stages(build->stages, all_dependencies, abstract_packages);
            if (stages.size() != 0) {
                build_output["stages"] = stages;
            }
            if (build_output.size() != 0) {
                package_output["build"] = build_output;
            }
        }

        const auto selections = option_selections.find(package.name);
        if (selections != option_selections.end()) {
            apply_option_selections(package_output, selections->second);
        }

        output["kez"][package.name] = package_output;
        return conditional_patches;
    }
}  // namespace

YAML::Node gen_user_config(const std::vector<std::string>& package_names, bool interactive) {
    return gen_user_config(package_names, interactive, configured_default_compiler(), {});
}

YAML::Node gen_user_config(const std::vector<std::string>& package_names, bool interactive,
                           const std::unordered_map<std::string, std::string>& version_overrides) {
    return gen_user_config(package_names, interactive, configured_default_compiler(),
                           version_overrides);
}

YAML::Node gen_user_config(const std::vector<std::string>& package_names, bool interactive,
                           const std::string& default_compiler) {
    return gen_user_config(package_names, interactive, default_compiler, {});
}

YAML::Node gen_user_config(const std::vector<std::string>& package_names, bool interactive,
                           const std::string& default_compiler,
                           const std::unordered_map<std::string, std::string>& version_overrides) {
    return gen_user_config(package_names, interactive, default_compiler, version_overrides, {});
}

YAML::Node gen_user_config(const std::vector<std::string>& package_names, bool interactive,
                           const std::string& default_compiler,
                           const std::unordered_map<std::string, std::string>& version_overrides,
                           const std::unordered_map<std::string, std::string>& implementations) {
    // A requested submodule is replaced by its parent package, so that asking
    // for e.g. `intel-oneapi-compilers` installs `intel-oneapi` at the parent's
    // version.  Any version override named after the submodule follows the
    // redirect onto the parent.
    std::vector<std::string> roots;
    roots.reserve(package_names.size());
    std::unordered_map<std::string, std::string> overrides = version_overrides;
    for (const std::string& requested : package_names) {
        const std::string target = install_target_package(requested);
        if (target != requested) {
            const auto override = overrides.find(requested);
            if (override != overrides.end()) {
                const std::string value = override->second;
                overrides.erase(override);
                overrides.emplace(target, value);
            }
        }
        // Several submodules may share one parent; collapse them onto a single
        // root so the target list does not repeat the parent.
        if (std::find(roots.begin(), roots.end(), target) == roots.end()) {
            roots.push_back(target);
        }
    }

    InteractiveOptionSelections option_selections;
    DependencyResolution resolution =
        resolve_dependencies(roots, interactive, &option_selections, overrides, implementations);
    const std::vector<std::string>& all_dependencies   = resolution.all_packages;
    const std::vector<std::string>& dependencies       = resolution.buildable_packages;
    const AbstractPackageSelections& abstract_packages = resolution.abstract_packages;

    if (dependencies.empty()) {
        std::string packages;
        for (const std::string& package : roots) {
            packages += (packages.empty() ? "" : " ") + package;
        }
        ERROR("No dependencies found for packages: " + packages);
        exit(EXIT_FAILURE);
    }

    YAML::Node output(YAML::NodeType::Map);
    output["kez"]    = YAML::Node(YAML::NodeType::Map);
    output["recipe"] = YAML::Node(YAML::NodeType::Map);

    output["recipe"]["abstract_packages"] = YAML::Node(YAML::NodeType::Map);
    std::vector<std::string> abstract_names;
    abstract_names.reserve(abstract_packages.size());
    for (const auto& selection : abstract_packages) {
        abstract_names.push_back(selection.first);
    }
    std::sort(abstract_names.begin(), abstract_names.end());
    for (const std::string& abstract_package : abstract_names) {
        output["recipe"]["abstract_packages"][abstract_package] =
            abstract_packages.at(abstract_package);
    }

    output["recipe"]["dependencies"] = all_dependencies;
    output["recipe"]["targets"]      = roots;

    const std::unordered_set<std::string> target_packages =
        resolved_targets(roots, abstract_packages);
    const std::unordered_set<std::string> all_dependency_set(all_dependencies.begin(),
                                                             all_dependencies.end());
    bool conditional_patches = false;
    for (const std::string& dependency : dependencies) {
        // Use the version that was resolved during dependency resolution.
        // If no version was explicitly resolved, "latest" is the default.
        const auto version_it = resolution.package_versions.find(dependency);
        const std::string ver =
            version_it == resolution.package_versions.end() ? "latest" : version_it->second;
        const PackageConfigPtr package = get_db_config(dependency, ver.substr(0, ver.find('@')));
        const bool package_conditions  = append_package_config(
            output, *package, all_dependencies, all_dependency_set, target_packages,
            abstract_packages, option_selections,
            required_build_compiler(*package, default_compiler, resolution.package_versions), ver,
            version_it != resolution.package_versions.end());
        conditional_patches = conditional_patches || package_conditions;
    }
    if (conditional_patches) {
        resolve_generated_patch_defaults(
            output, load_user_config_parser_settings(get_env_var("KEZ_WORKDIR")));
    }
    return output;
}
