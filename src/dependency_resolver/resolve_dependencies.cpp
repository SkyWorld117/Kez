#include <algorithm>
#include <cstdlib>
#include <database/config.hpp>
#include <database/config_selector.hpp>
#include <database/database.hpp>
#include <dependency_resolver/advisor.hpp>
#include <dependency_resolver/optional_dependencies.hpp>
#include <dependency_resolver/requirements.hpp>
#include <dependency_resolver/resolve_dependencies.hpp>
#include <dependency_resolver/toposort.hpp>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>
#include <utils/file_utils.hpp>
#include <utils/string_utils.hpp>
#include <utils/terminal_ui.hpp>

namespace {
    using DependencyConstraintMap =
        std::unordered_map<std::string, std::vector<DependencyConstraint>>;
    using PackageVersionMap = std::unordered_map<std::string, std::string>;

    struct OptionReference {
        std::string package;
        std::string option;
        std::vector<std::string> requirements;
    };

    /** @brief Mutable data accumulated during one dependency-resolution call. */
    struct ResolutionState {
        std::unordered_set<std::string> target_packages;
        bool interactive = false;
        std::filesystem::path database_root;
        DependencyGraph adjacency_list;
        std::unordered_set<std::string> system_packages;
        AbstractPackageSelections abstract_packages;
        std::vector<std::string> abstract_order;
        std::unordered_set<std::string> encountered_abstract_packages;
        std::unordered_map<std::string, bool> optional_package_choices;
        std::vector<std::string> optional_package_order;
        std::unordered_map<std::string, std::vector<OptionReference>> option_references;
        InteractiveOptionSelections option_selections;
        /** @brief Maps constrained or overridden packages to their globally resolved version. */
        PackageVersionMap package_versions;
        std::unordered_map<std::string, std::vector<std::string>> available_versions;
    };

    std::string resolve_abstract(const ResolutionState& state, const std::string& package_name) {
        const auto selected = state.abstract_packages.find(package_name);
        return selected == state.abstract_packages.end() ? package_name : selected->second;
    }

    /** @brief Match roots against the currently selected abstract implementations. */
    bool is_target(const ResolutionState& state, const std::string& package) {
        if (state.target_packages.count(package)) return true;
        for (const auto& root : state.target_packages)
            if (resolve_abstract(state, root) == package) return true;
        return false;
    }

    void validate_implementation(const std::string& abstract_package, const PackageConfig& config,
                                 const std::string& implementation) {
        if (std::find(config.implementations.begin(), config.implementations.end(),
                      implementation) == config.implementations.end()) {
            ERROR("Dependency advice selected '" + implementation +
                  "', which does not implement '" + abstract_package + "'");
            exit(EXIT_FAILURE);
        }
    }

    std::string select_implementation(ResolutionState& state, const std::string& abstract_package,
                                      const PackageConfig& config) {
        state.encountered_abstract_packages.insert(abstract_package);
        const auto selected = state.abstract_packages.find(abstract_package);
        if (selected != state.abstract_packages.end()) {
            validate_implementation(abstract_package, config, selected->second);
            return selected->second;
        }

        const std::string implementation = advise(abstract_package);
        validate_implementation(abstract_package, config, implementation);
        state.abstract_packages.emplace(abstract_package, implementation);
        state.abstract_order.push_back(abstract_package);
        if (!state.interactive) {
            INFO("Selected implementation for '" + abstract_package + "': " + implementation);
        }
        return implementation;
    }

    void register_option(ResolutionState& state, const std::string& requirement,
                         const std::string& package, const BuildOption& option) {
        const bool default_enabled =
            !option.enabled.has_value() || option.enabled->default_value.value_or(false);
        state.option_selections[package].emplace(option.name, default_enabled);

        std::vector<OptionReference>& references = state.option_references[requirement];
        const auto duplicate                     = std::find_if(
            references.begin(), references.end(), [&](const OptionReference& reference) {
                return reference.package == package && reference.option == option.name;
            });
        if (duplicate == references.end()) {
            references.push_back({package, option.name, option.requires});
        } else {
            for (const std::string& option_requirement : option.requires) {
                append_unique(duplicate->requirements, option_requirement);
            }
        }
    }

    bool optional_dependency_available(const ResolutionState& state,
                                       const std::string& dependency) {
        validate_package_name(dependency);
        return fs_regular_file(state.database_root / dependency / "latest.yaml");
    }

    void register_options(ResolutionState& state, const std::string& package,
                          const BuildConfiguration& configuration) {
        for (const BuildOption& option : configuration.options) {
            if (!option.user_configurable) {
                continue;
            }
            for (const std::string& requirement : option.requires) {
                register_option(state, requirement, package, option);
            }
        }
    }

    void register_optional_requirements(ResolutionState& state, const PackageConfig& config,
                                        const std::vector<std::string>& optional_dependencies) {
        for (const std::string& dependency : optional_dependencies) {
            const auto is_dependency = [&](const Dependency& dep) {
                return dep.name == dependency;
            };
            if (std::find_if(config.dependencies.begin(), config.dependencies.end(),
                             is_dependency) != config.dependencies.end()) {
                continue;
            }
            if (state.optional_package_choices.emplace(dependency, false).second) {
                state.optional_package_order.push_back(dependency);
            }
        }
        if (!config.build.has_value()) {
            return;
        }
        if (config.build->configurations.has_value()) {
            register_options(state, config.name, *config.build->configurations);
        }
        for (const BuildStage& stage : config.build->stages) {
            if (stage.configurations.has_value()) {
                register_options(state, config.name, *stage.configurations);
            }
        }
    }

    std::vector<std::string> select_dependencies(ResolutionState& state,
                                                 const PackageConfig& config,
                                                 bool record_selection) {
        std::vector<std::string> dependencies;
        dependencies.reserve(config.dependencies.size());
        for (const Dependency& dep : config.dependencies) {
            dependencies.push_back(dep.name);
        }
        const std::vector<std::string> optional_dependencies = get_optional_dependencies(config);
        std::vector<std::string> available_dependencies;

        bool printed_heading     = false;
        const auto print_heading = [&]() {
            if (!printed_heading) {
                INFO("Optional dependencies for '" + config.name + "':");
                printed_heading = true;
            }
        };
        for (const std::string& dependency : optional_dependencies) {
            if (std::find(dependencies.begin(), dependencies.end(), dependency) !=
                dependencies.end()) {
                continue;
            }
            if (!optional_dependency_available(state, dependency)) {
                if (record_selection) {
                    print_heading();
                    INFO("- Skip unavailable optional dependency: " + dependency);
                }
                continue;
            }
            available_dependencies.push_back(dependency);
        }

        if (state.interactive && record_selection) {
            register_optional_requirements(state, config, available_dependencies);
        }
        for (const std::string& dependency : available_dependencies) {
            bool include = true;
            if (state.interactive) {
                const auto choice = state.optional_package_choices.find(dependency);
                include = choice != state.optional_package_choices.end() && choice->second;
            }
            if (!state.interactive && record_selection) {
                print_heading();
                INFO("- Include optional dependency: " + dependency);
            }
            if (include) append_unique(dependencies, dependency);
        }
        return dependencies;
    }

    std::string selected_version(const PackageVersionMap& package_versions,
                                 const std::string& package_name) {
        const auto version = package_versions.find(package_name);
        if (version == package_versions.end()) return "latest";
        return version->second.substr(0, version->second.find('@'));
    }

    void collect_constraints(ResolutionState& state, const PackageConfig& config,
                             DependencyConstraintMap& dependency_constraints) {
        for (const Dependency& dep : config.dependencies) {
            if (dep.constraints.empty()) {
                continue;
            }
            std::string name      = dep.name;
            const auto dependency = get_db_config(name);
            if (dependency->type == PackageType::Abstract)
                name = select_implementation(state, name, *dependency);
            std::vector<DependencyConstraint>& constraints = dependency_constraints[name];
            for (const DependencyConstraint& constraint : dep.constraints) {
                if (std::find(constraints.begin(), constraints.end(), constraint) ==
                    constraints.end()) {
                    constraints.push_back(constraint);
                }
            }
        }
    }

    bool version_satisfies_constraints(const std::string& version,
                                       const std::vector<DependencyConstraint>& constraints) {
        for (const DependencyConstraint& constraint : constraints) {
            if (!version_satisfies_constraint(version, constraint)) return false;
        }
        return true;
    }

    std::string concrete_version(const std::string& package, const std::string& version) {
        if (version != "latest") return version.substr(0, version.find('@'));
        const auto config = get_db_config(package);
        return config->source && !config->source->releases.empty()
                   ? config->source->releases.front().version
                   : "latest";
    }

    /** @brief Constraints and unresolved leaves in a partially selected recipe graph. */
    struct CandidateGraph {
        DependencyConstraintMap constraints;
        std::vector<std::string> unresolved;
        std::unordered_set<std::string> visited;
        std::unordered_set<std::string> active;
        std::string failure;
    };

    bool discover_selected_graph(ResolutionState& state, const std::string& package,
                                 PackageVersionMap& versions, CandidateGraph& graph,
                                 const PackageVersionMap* defaults = nullptr) {
        if (defaults != nullptr) {
            const auto override = defaults->find(package);
            versions.emplace(package, override == defaults->end() ? "latest" : override->second);
        }
        auto config = get_db_config(package, selected_version(versions, package));
        if (config->type == PackageType::Abstract) {
            if (defaults != nullptr) versions.erase(package);
            return discover_selected_graph(state, select_implementation(state, package, *config),
                                           versions, graph, defaults);
        }
        if (defaults != nullptr) {
            const auto constraints = graph.constraints.find(package);
            if (constraints != graph.constraints.end() &&
                !version_satisfies_constraints(concrete_version(package, versions.at(package)),
                                               constraints->second))
                return false;
        }
        if (graph.active.count(package)) {
            graph.failure = "Dependency cycle detected involving '" + package + "'";
            return false;
        }
        if (!graph.visited.insert(package).second) return true;
        if (!versions.count(package)) {
            graph.unresolved.push_back(package);
            return true;
        }
        if (config->type == PackageType::System ||
            (config->type == PackageType::MPI && !is_target(state, package)))
            return true;
        graph.active.insert(package);
        collect_constraints(state, *config, graph.constraints);
        for (const auto& dependency : select_dependencies(state, *config, false))
            if (!discover_selected_graph(state, dependency, versions, graph, defaults))
                return false;
        graph.active.erase(package);
        return true;
    }

    /** @brief Enumerate fallback releases lazily; unconstrained latest recipes stay cheap. */
    const std::vector<std::string>& available_versions(ResolutionState& state,
                                                       const std::string& package) {
        auto cached = state.available_versions.find(package);
        if (cached != state.available_versions.end()) return cached->second;
        std::vector<std::string> versions;
        for (const auto& config : get_all_db_configs(package))
            if (config->source)
                for (const auto& release : config->source->releases)
                    append_unique(versions, release.version);
        std::sort(versions.begin(), versions.end(), [](const auto& left, const auto& right) {
            return compare_versions(left, right) > 0;
        });
        return state.available_versions.emplace(package, std::move(versions)).first->second;
    }

    /**
     * @brief Resolve an already-compatible latest/override graph in one traversal.
     *
     * Selecting defaults as nodes are discovered avoids revisiting the growing
     * graph for every assignment. Check all incoming constraints after discovery.
     * A constrained default must also be the highest available release, preserving
     * the exhaustive search's preference even if a recipe lists releases out of order.
     * Conflicts, cycles, and other version choices use the backtracking search below.
     */
    bool try_default_versions(ResolutionState& state, const std::vector<std::string>& roots,
                              const PackageVersionMap& overrides, PackageVersionMap& versions) {
        CandidateGraph graph;
        for (const auto& root : roots)
            if (!discover_selected_graph(state, root, versions, graph, &overrides)) return false;
        for (const auto& [package, constraints] : graph.constraints) {
            const std::string version = concrete_version(package, versions.at(package));
            if (!version_satisfies_constraints(version, constraints)) return false;
            if (overrides.count(package)) continue;
            const auto& available = available_versions(state, package);
            if (available.empty() || available.front() != version) return false;
            versions[package] = version;
        }
        return true;
    }

    /**
     * @brief Select recipes before collecting their transitive constraints.
     *
     * Only assigned recipes contribute edges. If a later requirement conflicts,
     * backtrack to another release and rebuild the constraints from that graph;
     * constraints belonging to a discarded recipe never survive into its replacement.
     */
    bool search_package_versions(ResolutionState& state, const std::vector<std::string>& roots,
                                 const PackageVersionMap& overrides, PackageVersionMap& versions,
                                 std::string& failure) {
        CandidateGraph graph;
        for (const auto& root : roots) {
            if (!discover_selected_graph(state, root, versions, graph)) {
                failure = graph.failure;
                return false;
            }
        }
        for (const auto& [package, constraints] : graph.constraints) {
            const auto selected = versions.find(package);
            if (selected != versions.end() &&
                !version_satisfies_constraints(concrete_version(package, selected->second),
                                               constraints)) {
                failure =
                    "No available version of '" + package + "' satisfies the required constraints";
                return false;
            }
        }
        if (graph.unresolved.empty()) return true;
        // Resolve constrained leaves first to prune incompatible branches early.
        const auto constrained =
            std::find_if(graph.unresolved.begin(), graph.unresolved.end(),
                         [&](const auto& name) { return graph.constraints.count(name); });
        const std::string package =
            constrained == graph.unresolved.end() ? graph.unresolved.front() : *constrained;
        const auto& constraints = graph.constraints[package];
        const auto overridden   = overrides.find(package);
        if (overridden != overrides.end()) {
            versions[package] = overridden->second;
            if (search_package_versions(state, roots, overrides, versions, failure)) return true;
        } else {
            if (constraints.empty()) {
                versions[package] = "latest";
                if (search_package_versions(state, roots, overrides, versions, failure))
                    return true;
            }
            const auto latest = concrete_version(package, "latest");
            for (const auto& version : available_versions(state, package)) {
                if ((constraints.empty() && version == latest) ||
                    !version_satisfies_constraints(version, constraints))
                    continue;
                versions[package] = version;
                if (search_package_versions(state, roots, overrides, versions, failure))
                    return true;
            }
        }
        versions.erase(package);
        if (failure.empty())
            failure =
                "No available version of '" + package + "' satisfies the required constraints";
        return false;
    }

    PackageVersionMap resolve_package_versions(
        ResolutionState& state, const std::vector<std::string>& package_names,
        const std::unordered_map<std::string, std::string>& version_overrides) {
        PackageVersionMap versions;
        std::string failure;
        if (!try_default_versions(state, package_names, version_overrides, versions)) {
            versions.clear();
            if (!search_package_versions(state, package_names, version_overrides, versions,
                                         failure)) {
                ERROR(failure);
                exit(EXIT_FAILURE);
            }
        }
        for (auto item = versions.begin(); item != versions.end();) {
            if (item->second == "latest" && !version_overrides.count(item->first))
                item = versions.erase(item);
            else
                ++item;
        }
        return versions;
    }

    void build_adjacency_list(ResolutionState& state, const std::string& package_name) {
        if (state.adjacency_list.find(package_name) != state.adjacency_list.end()) {
            return;
        }

        PackageConfigPtr config =
            get_db_config(package_name, selected_version(state.package_versions, package_name));
        std::string concrete_package = package_name;
        if (config->type == PackageType::Abstract) {
            concrete_package = select_implementation(state, package_name, *config);
            if (state.adjacency_list.find(concrete_package) != state.adjacency_list.end()) {
                return;
            }
            config = get_db_config(concrete_package,
                                   selected_version(state.package_versions, concrete_package));
        }

        if (config->type == PackageType::System) {
            state.adjacency_list[concrete_package] = {};
            state.system_packages.insert(concrete_package);
            return;
        }
        if (config->type == PackageType::MPI && !is_target(state, concrete_package)) {
            state.adjacency_list[concrete_package] = {};
            return;
        }

        std::vector<std::string> dependencies  = select_dependencies(state, *config, true);
        state.adjacency_list[concrete_package] = dependencies;
        for (const std::string& dependency : dependencies) {
            build_adjacency_list(state, dependency);
        }
    }

    void build_graph(ResolutionState& state, const std::vector<std::string>& package_names,
                     const std::unordered_map<std::string, std::string>& version_overrides = {}) {
        state.adjacency_list.clear();
        state.system_packages.clear();
        state.encountered_abstract_packages.clear();
        state.package_versions = resolve_package_versions(state, package_names, version_overrides);
        state.encountered_abstract_packages.clear();
        for (const std::string& package_name : package_names) {
            build_adjacency_list(state, package_name);
        }
    }

    DependencyGraph unify_adjacency_list(const ResolutionState& state) {
        DependencyGraph unified;
        for (const auto& [package, dependencies] : state.adjacency_list) {
            std::vector<std::string>& unified_dependencies =
                unified[resolve_abstract(state, package)];
            for (const std::string& dependency : dependencies) {
                append_unique(unified_dependencies, resolve_abstract(state, dependency));
            }
        }
        return unified;
    }

    void update_optional_package_choices(ResolutionState& state) {
        for (auto& choice : state.optional_package_choices) {
            choice.second = false;
        }
        for (const auto& group : state.option_references) {
            const std::vector<OptionReference>& references = group.second;
            for (const OptionReference& reference : references) {
                const auto package = state.option_selections.find(reference.package);
                if (package == state.option_selections.end()) {
                    continue;
                }
                const auto option = package->second.find(reference.option);
                if (option == package->second.end() || !option->second) {
                    continue;
                }
                for (const std::string& requirement : reference.requirements) {
                    const auto optional = state.optional_package_choices.find(requirement);
                    if (optional != state.optional_package_choices.end()) {
                        optional->second = true;
                    }
                }
            }
        }
    }

    void select_build_options(
        ResolutionState& state, const std::vector<std::string>& package_names,
        const std::unordered_map<std::string, std::string>& version_overrides = {}) {
        std::unordered_set<std::string> prompted;
        while (true) {
            build_graph(state, package_names, version_overrides);
            std::vector<std::string> unprompted;
            for (const std::string& dependency : state.optional_package_order) {
                if (prompted.find(dependency) == prompted.end()) {
                    unprompted.push_back(dependency);
                }
            }
            if (unprompted.empty()) {
                return;
            }

            for (const std::string& dependency : unprompted) {
                prompted.insert(dependency);
                const auto group = state.option_references.find(dependency);
                if (group == state.option_references.end()) {
                    continue;
                }

                std::vector<const OptionReference*> available;
                std::vector<std::string> labels;
                std::vector<bool> selected;
                for (const OptionReference& reference : group->second) {
                    available.push_back(&reference);
                    labels.push_back(reference.package + "." + reference.option);
                    selected.push_back(
                        state.option_selections[reference.package][reference.option]);
                }
                if (available.empty()) {
                    continue;
                }

                INFO("Optional package " + dependency + " is required by the following options:");
                selected = terminal_select_multiple("Do you want to enable the following options?",
                                                    labels, selected);
                for (std::size_t index = 0; index < available.size(); ++index) {
                    state.option_selections[available[index]->package][available[index]->option] =
                        selected[index];
                }
            }
            update_optional_package_choices(state);
        }
    }

    void select_abstract_packages(
        ResolutionState& state, const std::vector<std::string>& package_names,
        const std::unordered_map<std::string, std::string>& version_overrides = {}) {
        std::size_t prompted = 0;
        while (true) {
            while (prompted < state.abstract_order.size()) {
                const std::string abstract_package = state.abstract_order[prompted++];
                const PackageConfigPtr config      = get_db_config(abstract_package);
                INFO("Abstract package " + abstract_package +
                     " has the following implementations:");
                const std::optional<std::size_t> selected = terminal_select_one(
                    "Do you want to use the following implementation?", config->implementations);
                if (selected.has_value()) {
                    state.abstract_packages[abstract_package] = config->implementations[*selected];
                } else {
                    state.abstract_packages[abstract_package] = advise(abstract_package);
                    validate_implementation(abstract_package, *config,
                                            state.abstract_packages[abstract_package]);
                }
                INFO("Selected implementation for '" + abstract_package +
                     "': " + state.abstract_packages[abstract_package]);
            }

            build_graph(state, package_names, version_overrides);
            if (prompted == state.abstract_order.size()) {
                return;
            }
        }
    }

    std::vector<std::string> filter_system_packages(
        const std::vector<std::string>& packages,
        const std::unordered_set<std::string>& system_packages) {
        std::vector<std::string> filtered;
        filtered.reserve(packages.size());
        for (const std::string& package : packages) {
            if (system_packages.find(package) == system_packages.end()) {
                filtered.push_back(package);
            }
        }
        return filtered;
    }
}  // namespace

DependencyResolution resolve_dependencies(const std::vector<std::string>& package_names,
                                          bool interactive) {
    return resolve_dependencies(package_names, interactive, nullptr);
}

DependencyResolution resolve_dependencies(const std::vector<std::string>& package_names,
                                          bool interactive,
                                          InteractiveOptionSelections* option_selections) {
    return resolve_dependencies(package_names, interactive, option_selections, {});
}

DependencyResolution resolve_dependencies(
    const std::vector<std::string>& package_names, bool interactive,
    InteractiveOptionSelections* option_selections,
    const std::unordered_map<std::string, std::string>& version_overrides) {
    return resolve_dependencies(package_names, interactive, option_selections, version_overrides,
                                {});
}

DependencyResolution resolve_dependencies(
    const std::vector<std::string>& package_names, bool interactive,
    InteractiveOptionSelections* option_selections,
    const std::unordered_map<std::string, std::string>& version_overrides,
    const AbstractPackageSelections& implementations) {
    if (option_selections != nullptr) {
        option_selections->clear();
    }
    if (package_names.empty()) {
        return {};
    }

    ResolutionState state;
    state.abstract_packages = implementations;
    state.target_packages.insert(package_names.begin(), package_names.end());
    state.interactive   = interactive;
    state.database_root = get_env_var("KEZ_DB");
    if (interactive) {
        select_build_options(state, package_names, version_overrides);
        select_abstract_packages(state, package_names, version_overrides);
    } else {
        build_graph(state, package_names, version_overrides);
    }

    for (auto selection = state.abstract_packages.begin();
         selection != state.abstract_packages.end();) {
        if (state.encountered_abstract_packages.find(selection->first) ==
            state.encountered_abstract_packages.end()) {
            selection = state.abstract_packages.erase(selection);
        } else {
            ++selection;
        }
    }

    std::vector<std::string> all_packages = topological_sort(unify_adjacency_list(state));
    std::reverse(all_packages.begin(), all_packages.end());
    std::vector<std::string> filtered_packages =
        filter_system_packages(all_packages, state.system_packages);
    if (option_selections != nullptr) {
        *option_selections = std::move(state.option_selections);
    }
    return DependencyResolution {std::move(all_packages), std::move(filtered_packages),
                                 std::move(state.abstract_packages),
                                 std::move(state.package_versions)};
}
