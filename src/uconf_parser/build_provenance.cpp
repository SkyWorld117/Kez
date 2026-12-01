/** @file build_provenance.cpp
 * @brief Build-input snapshots and dependency identities for rendered command plans.
 */
#include <algorithm>
#include <dependency_resolver/toposort.hpp>
#include <uconf_parser/parser_internal.hpp>
#include <utils/string_utils.hpp>

namespace {
    /** @brief Describe build inputs without transient fetch/cache command choices. */
    YAML::Node package_build_inputs(const ParsedUserPackage& package,
                                    UserConfigParserContext& context) {
        context.current_package = package.requested_name;
        YAML::Node inputs;
        inputs["configuration"] = YAML::Clone(package.user_config);
        inputs["recipe"]        = YAML::Clone(package.database_config->recipe_document);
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

}  // namespace

/** @brief Include dependency identities so changing a library rebuilds its consumers too. */
void attach_build_provenance(BashCommandPlan& plan, UserConfigParserContext& context,
                             const RenderedCommandMap& rendered) {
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
        const auto& source                   = rendered.at(package.package);
        std::vector<std::string> build_commands;
        build_commands.reserve(package.commands.size() - (source.source_end - source.source_begin));
        build_commands.insert(build_commands.end(), package.commands.begin(),
                              package.commands.begin() + source.source_begin);
        build_commands.insert(build_commands.end(), package.commands.begin() + source.source_end,
                              package.commands.end());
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
