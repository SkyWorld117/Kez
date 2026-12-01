#include <algorithm>
#include <cctype>
#include <database/config_selector.hpp>
#include <filesystem>
#include <queue>
#include <rebuild/rebuild.hpp>
#include <string>
#include <uconf_parser/user_config_parser.hpp>
#include <unordered_map>
#include <unordered_set>
#include <utils/colored_io.hpp>
#include <utils/string_utils.hpp>
#include <utils/yaml_utils.hpp>
#include <vector>

namespace {
    std::filesystem::path installed_record(const std::filesystem::path& prefix,
                                           std::string package) {
        for (auto& character : package) {
            const auto byte = static_cast<unsigned char>(character);
            if (!(std::isalnum(byte) || character == '_' || character == '.' || character == '@' ||
                  character == '+' || character == '-'))
                character = '_';
        }
        return prefix / ".kez/installed" / (package + ".yaml");
    }

}  // namespace

std::vector<std::string> load_rebuild_packages(const std::filesystem::path& env_prefix) {
    auto packages        = load_installed_packages(env_prefix);
    const auto directory = env_prefix / ".kez/installed";
    if (!std::filesystem::is_directory(directory)) return packages;
    std::vector<std::filesystem::path> records;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
        if (entry.is_regular_file() && entry.path().extension() == ".yaml")
            records.push_back(entry.path());
    std::sort(records.begin(), records.end());
    for (const auto& path : records) {
        const auto record = load_yaml_file(path);
        if (!yaml_has(record, "package")) {
            ERROR("Installed build record is missing its package name: " + path.string());
            exit(EXIT_FAILURE);
        }
        const auto package = yaml_scalar(record["package"], "installed package name");
        validate_package_name(package);
        append_unique(packages, package);
    }
    return packages;
}

void remove_installed_record(const std::filesystem::path& env_prefix, const std::string& package) {
    const auto path = installed_record(env_prefix, package);
    std::error_code error;
    for (const auto& file : {path, std::filesystem::path(path.string() + ".fingerprint")}) {
        std::filesystem::remove(file, error);
        if (error) {
            ERROR("Cannot remove installed build record: " + error.message());
            exit(EXIT_FAILURE);
        }
    }
}

std::vector<std::string> load_installed_packages(const std::filesystem::path& env_prefix) {
    const std::filesystem::path state_file = env_prefix / "state.yaml";
    if (!std::filesystem::is_regular_file(state_file)) {
        return {};
    }

    const YAML::Node document = load_yaml_file(state_file);

    std::vector<std::string> packages;
    if (!yaml_has(document, "state")) {
        return packages;
    }
    const YAML::Node state = document["state"];
    if (state.IsNull()) {
        // `state:` with no entries (a freshly initialized environment) parses as null.
        return packages;
    }
    if (!state.IsSequence()) {
        ERROR("state.yaml 'state' entry must be a sequence: " + state_file.string());
        exit(EXIT_FAILURE);
    }
    for (const YAML::Node& entry : state) {
        if (!entry.IsScalar()) {
            ERROR("state.yaml contains a non-scalar package entry: " + state_file.string());
            exit(EXIT_FAILURE);
        }
        packages.push_back(entry.as<std::string>());
    }
    return packages;
}

std::unordered_map<std::string, std::vector<std::string>> build_dependents_map(
    const BashCommandPlan& plan) {
    std::unordered_map<std::string, std::vector<std::string>> dependents;
    for (const PackageCommands& package : plan) {
        for (const std::string& dependency : package.dependencies) {
            append_unique(dependents[dependency], package.package);
        }
    }
    return dependents;
}

std::vector<std::string> compute_rebuild_set(const BashCommandPlan& plan,
                                             const std::string& target) {
    const std::unordered_map<std::string, std::vector<std::string>> dependents =
        build_dependents_map(plan);

    // BFS over the inverted dependency graph to collect all transitive
    // dependents of the target package.
    std::unordered_set<std::string> visited;
    visited.insert(target);
    std::queue<std::string> frontier;
    frontier.push(target);
    while (!frontier.empty()) {
        const std::string current = frontier.front();
        frontier.pop();
        const auto found = dependents.find(current);
        if (found == dependents.end()) {
            continue;
        }
        for (const std::string& dependent : found->second) {
            if (visited.insert(dependent).second) {
                frontier.push(dependent);
            }
        }
    }

    // Emit in plan order so dependents precede the packages they depend on.
    std::vector<std::string> rebuild_set;
    for (const PackageCommands& package : plan) {
        if (visited.find(package.package) != visited.end()) {
            rebuild_set.push_back(package.package);
        }
    }
    return rebuild_set;
}

BashCommandPlan filter_plan(const BashCommandPlan& plan, const std::vector<std::string>& keep) {
    const std::unordered_set<std::string> keep_set(keep.begin(), keep.end());
    BashCommandPlan filtered;
    filtered.reserve(keep.size());
    for (const PackageCommands& package : plan) {
        if (keep_set.find(package.package) != keep_set.end()) {
            filtered.push_back(package);
        }
    }
    return filtered;
}
